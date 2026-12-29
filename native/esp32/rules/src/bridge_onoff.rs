//! Matter OnOff server for an independently controlled bridged endpoint.
use core::future::Future;

use embassy_time::{Duration, with_timeout};
use rs_matter::{
    dm::{Cluster, Dataver, InvokeContext, ReadContext, clusters::decl::on_off},
    error::{Error, ErrorCode},
    utils::sync::{MaybeSend, MaybeSendSync},
};

const OPERATION_TIMEOUT: Duration = Duration::from_secs(5);

#[derive(Clone, Copy)]
pub(crate) enum OnOffAction {
    Set(bool),
    Toggle,
}

#[derive(Clone, Copy)]
pub(crate) enum BackendError {
    Busy,
    Offline,
    Timeout,
    Unconfirmed,
}

impl From<BackendError> for Error {
    fn from(error: BackendError) -> Self {
        match error {
            BackendError::Busy => ErrorCode::Busy,
            BackendError::Timeout => ErrorCode::RxTimeout,
            BackendError::Offline | BackendError::Unconfirmed => ErrorCode::Failure,
        }
        .into()
    }
}

pub(crate) trait OnOffBackend: MaybeSendSync {
    /// A current physical read. Disconnected or stale state returns an error.
    fn read_fresh(&self) -> impl Future<Output = Result<bool, BackendError>> + MaybeSend;

    /// Serialize with other writers and finish only after a correlated readback.
    /// Toggle means read current state, set its inverse and verify, without retrying
    /// a possibly applied write. Drop/timeout must not reuse a pending response
    /// for the next operation. Return the confirmed physical state on success.
    fn apply_confirmed(
        &self,
        action: OnOffAction,
    ) -> impl Future<Output = Result<bool, BackendError>> + MaybeSend;
}

pub(crate) const ON_OFF_CLUSTER: Cluster<'static> = on_off::FULL_CLUSTER
    .with_features(0)
    .with_attrs(|attr, _, _| attr.is_system() || attr.id == on_off::AttributeId::OnOff as u32)
    .with_cmds(|cmd, _, _| {
        matches!(
            on_off::CommandId::try_from(cmd.id),
            Ok(on_off::CommandId::Off | on_off::CommandId::On | on_off::CommandId::Toggle)
        )
    })
    .with_events(|_, _, _| false);

pub(crate) struct BridgeOnOff<B> {
    dataver: Dataver,
    pub(crate) backend: B,
}

impl<B: OnOffBackend> BridgeOnOff<B> {
    pub(crate) fn new(dataver: Dataver, backend: B) -> Self {
        Self { dataver, backend }
    }

    pub(crate) async fn read(&self) -> Result<bool, Error> {
        Ok(with_timeout(OPERATION_TIMEOUT, self.backend.read_fresh())
            .await
            .map_err(|_| BackendError::Timeout)??)
    }

    async fn apply(&self, ctx: impl InvokeContext, action: OnOffAction) -> Result<(), Error> {
        let observed = with_timeout(OPERATION_TIMEOUT, self.backend.apply_confirmed(action))
            .await
            .map_err(|_| BackendError::Timeout)??;
        if matches!(action, OnOffAction::Set(expected) if observed != expected) {
            return Err(BackendError::Unconfirmed.into());
        }
        // The InteractionModel marks subscriptions dirty and bumps this
        // cluster's data version in response to this notification.
        ctx.notify_own_attr_changed(on_off::AttributeId::OnOff as _);
        Ok(())
    }
}

impl<B: OnOffBackend> on_off::ClusterAsyncHandler for BridgeOnOff<B> {
    const CLUSTER: Cluster<'static> = ON_OFF_CLUSTER;

    fn dataver(&self) -> u32 {
        self.dataver.get()
    }

    fn dataver_changed(&self) {
        self.dataver.changed();
    }

    async fn on_off(&self, _ctx: impl ReadContext) -> Result<bool, Error> {
        self.read().await
    }

    async fn handle_off(&self, ctx: impl InvokeContext) -> Result<(), Error> {
        self.apply(ctx, OnOffAction::Set(false)).await
    }

    async fn handle_on(&self, ctx: impl InvokeContext) -> Result<(), Error> {
        self.apply(ctx, OnOffAction::Set(true)).await
    }

    async fn handle_toggle(&self, ctx: impl InvokeContext) -> Result<(), Error> {
        self.apply(ctx, OnOffAction::Toggle).await
    }

    async fn handle_off_with_effect(
        &self,
        _ctx: impl InvokeContext,
        _request: on_off::OffWithEffectRequest<'_>,
    ) -> Result<(), Error> {
        Err(ErrorCode::CommandNotFound.into())
    }

    async fn handle_on_with_recall_global_scene(
        &self,
        _ctx: impl InvokeContext,
    ) -> Result<(), Error> {
        Err(ErrorCode::CommandNotFound.into())
    }

    async fn handle_on_with_timed_off(
        &self,
        _ctx: impl InvokeContext,
        _request: on_off::OnWithTimedOffRequest<'_>,
    ) -> Result<(), Error> {
        Err(ErrorCode::CommandNotFound.into())
    }
}
