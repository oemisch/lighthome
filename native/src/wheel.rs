//! BILRESA Switch events over a Matter event subscription.
use rs_matter::dm::clusters::decl::switch::{EventId, MultiPressComplete, MultiPressOngoing};
use rs_matter::error::{Error, ErrorCode};
use rs_matter::im::{
    EventData, EventPath, EventResp, GenericPath, IMStatusCode, ImClient, OpCode,
    PROTO_ID_INTERACTION_MODEL, ReportDataResp, StatusResp, SubscribeOutcome,
};
use rs_matter::tlv::{FromTLV, TLVElement};
use rs_matter::transport::Transport;
use rs_matter::transport::exchange::Exchange;
use rs_matter::transport::session::SessionMode;
use core::num::NonZeroU8;
#[cfg(not(target_os = "none"))]
use std::sync::OnceLock;

// The same subscription parser is compiled into the bare-metal controller.
#[cfg(target_os = "none")]
macro_rules! eprintln { ($($arg:tt)*) => { let _ = core::format_args!($($arg)*); } }

const SWITCH: u32 = 0x003b;
const INITIAL_PRESS: u8 = EventId::InitialPress as u8;
const MULTI_PRESS_ONGOING: u8 = EventId::MultiPressOngoing as u8;
const MULTI_PRESS_COMPLETE: u8 = EventId::MultiPressComplete as u8;

#[derive(Clone, Copy, Debug)]
pub struct WheelEvent {
    pub endpoint: u16,
    pub kind: u8,
    pub number: u64,
    pub count: u8,
}

#[derive(Clone, Copy, Debug)]
pub struct WheelSubscription {
    pub id: u32,
    pub max_interval: u16,
}

#[cfg(target_os = "none")]
fn trace_enabled() -> bool { false }

#[cfg(not(target_os = "none"))]
fn trace_enabled() -> bool {
    static ENABLED: OnceLock<bool> = OnceLock::new();
    *ENABLED.get_or_init(|| std::env::var_os("LIGHTHOME_TRACE_WHEELS").is_some())
}

pub async fn subscribe(exchange: Exchange<'_>) -> Result<WheelSubscription, Error> {
    let paths = [INITIAL_PRESS, MULTI_PRESS_ONGOING, MULTI_PRESS_COMPLETE].map(|kind| {
        // Match the deployed client's urgent delivery. Without this hint a
        // publisher can queue a physical input until its periodic report.
        EventPath {
            is_urgent: Some(true),
            ..EventPath::from_gp(&GenericPath::new(None, Some(SWITCH), Some(u32::from(kind))))
        }
    });
    let mut priming = exchange
        .subscribe_with(|builder| {
            builder
                .keep_subs(false)?
                .min_int_floor(0)?
                .max_int_ceil(60)?
                .event_requests_from(&paths)?
                .fabric_filtered(true)?
                .end()
        })
        .await?;
    // A publisher may include historical button events in its priming reports.
    // Only unsolicited reports after establishment drive the lighting rules.
    loop {
        if trace_enabled() {
            let report = priming.response()?;
            let entries = report
                .event_reports
                .map_or(0, |events| events.iter().count());
            eprintln!("Matter wheel priming events discarded: {entries}");
        }
        match priming.complete().await? {
            SubscribeOutcome::NextChunk(next) => priming = next,
            SubscribeOutcome::Established(response) => {
                return Ok(WheelSubscription {
                    id: response.subscription_id,
                    max_interval: response.max_int,
                });
            }
        }
    }
}

fn decode(data: EventData<'_>) -> Result<Option<WheelEvent>, Error> {
    let Some(endpoint @ 1..=9) = data.path.endpoint else {
        return Ok(None);
    };
    if data.path.cluster != Some(SWITCH) {
        return Ok(None);
    }

    let kind = data.path.event.and_then(|id| u8::try_from(id).ok());
    let (kind, count) = match kind {
        Some(INITIAL_PRESS) => (INITIAL_PRESS, 0),
        Some(MULTI_PRESS_ONGOING) => (
            MULTI_PRESS_ONGOING,
            MultiPressOngoing::new(data.data).current_number_of_presses_counted()?,
        ),
        Some(MULTI_PRESS_COMPLETE) => (
            MULTI_PRESS_COMPLETE,
            MultiPressComplete::new(data.data).total_number_of_presses_counted()?,
        ),
        _ => return Ok(None),
    };
    Ok(Some(WheelEvent {
        endpoint,
        kind,
        number: data.event_number,
        count,
    }))
}

/// Receive one unsolicited subscription exchange. The callbacks must return
/// immediately so the publisher gets its Interaction Model acknowledgement.
pub async fn receive(
    transport: &Transport,
    fabric: NonZeroU8,
    subscription: impl FnMut(u64, u32) -> bool,
    event: impl FnMut(u64, WheelEvent),
) -> Result<(), Error> {
    receive_completed(transport, fabric, subscription, event, || {}).await
}

/// Runs the last callback once after a valid final chunk, before the reliable
/// status response can stall on a sleepy publisher. Never call it per retry.
pub async fn receive_completed(
    transport: &Transport,
    fabric: NonZeroU8,
    mut subscription: impl FnMut(u64, u32) -> bool,
    mut event: impl FnMut(u64, WheelEvent),
    mut complete: impl FnMut(),
) -> Result<(), Error> {
    let mut exchange = Exchange::accept(transport).await?;
    let node = transport
        .with_sessions(|sessions| {
            let session = sessions.get(exchange.id().session_id())?;
            match session.get_session_mode() {
                SessionMode::Case { fab_idx, .. } if *fab_idx == fabric => {
                    session.get_peer_node_id()
                }
                _ => None,
            }
        })
        .ok_or(ErrorCode::Invalid)?;
    let mut expected = None;
    let mut clean = true;
    loop {
        let (more, suppress, status) = {
            let rx = exchange.recv().await?;
            let meta = rx.meta();
            if meta.proto_id != PROTO_ID_INTERACTION_MODEL
                || meta.proto_opcode != OpCode::ReportData as u8
            {
                return Err(ErrorCode::InvalidOpcode.into());
            }
            let report = ReportDataResp::from_tlv(&TLVElement::new(rx.payload()))?;
            let more = report.more_chunks.unwrap_or(false);
            let suppress = report.suppress_response.unwrap_or(false);
            let status = if more && suppress {
                IMStatusCode::InvalidAction
            } else if let Some(id) = report.subscription_id
                && expected.is_none_or(|prior| prior == id)
                && subscription(node, id)
            {
                expected = Some(id);
                let mut delivered = 0;
                let mut ignored = 0;
                let mut invalid = 0;
                if let Some(reports) = report.event_reports {
                    for report in reports.iter() {
                        match report {
                            Ok(EventResp::Data(data)) => match decode(data) {
                                Ok(Some(message)) => {
                                    event(node, message);
                                    delivered += 1;
                                }
                                Ok(None) => ignored += 1,
                                Err(_) => invalid += 1,
                            },
                            Ok(EventResp::Status(_)) => ignored += 1,
                            Err(_) => invalid += 1,
                        }
                    }
                }
                clean &= invalid == 0;
                if trace_enabled() {
                    eprintln!(
                        "Matter wheel report: {delivered} decoded, {ignored} ignored, {invalid} malformed"
                    );
                }
                IMStatusCode::Success
            } else {
                IMStatusCode::InvalidSubscription
            };
            if trace_enabled() && status != IMStatusCode::Success {
                eprintln!("Matter wheel report rejected: {status:?}");
            }
            (more, suppress, status)
        };

        if clean && !more && status == IMStatusCode::Success {
            complete();
        }
        if !suppress || status != IMStatusCode::Success {
            exchange
                .send_with(|_, buffer| {
                    StatusResp::write(buffer, status)?;
                    Ok(Some(OpCode::StatusResponse.into()))
                })
                .await?;
        }
        if !more || status != IMStatusCode::Success {
            return exchange.acknowledge().await;
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use rs_matter::im::{EventDataTimestamp, EventPriority};

    #[test]
    fn switch_press_count_and_endpoint_are_preserved() {
        let payload = [0x15, 0x24, 0x00, 0x01, 0x24, 0x01, 0x09, 0x18];
        for kind in [INITIAL_PRESS, MULTI_PRESS_ONGOING, MULTI_PRESS_COMPLETE] {
            let path = EventPath::from_gp(&GenericPath::new(
                Some(7),
                Some(SWITCH),
                Some(u32::from(kind)),
            ));
            let data = EventData::new(
                path,
                123,
                EventPriority::Info,
                EventDataTimestamp::SystemTimestamp(1),
                TLVElement::new(&payload),
            );
            let decoded = decode(data).unwrap().unwrap();
            assert_eq!(decoded.endpoint, 7);
            assert_eq!(decoded.number, 123);
            assert_eq!(decoded.kind, kind);
            assert_eq!(decoded.count, if kind == INITIAL_PRESS { 0 } else { 9 });
        }
    }
}
