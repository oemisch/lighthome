//! Narrow LevelControl surface for the bridge probe. The Zigbee adapter
//! supports MoveToLevel and MoveToLevelWithOnOff with short transitions.
use crate::bridge_onoff::BackendError;
use core::future::Future;
use embassy_time::{Duration, with_timeout};
use rs_matter::{
    dm::{
        Cluster, Dataver, InvokeContext, ReadContext, WriteContext,
        clusters::decl::level_control as level,
    },
    error::{Error, ErrorCode},
    tlv::Nullable,
    utils::sync::{MaybeSend, MaybeSendSync},
};

const TIMEOUT: Duration = Duration::from_secs(5);

pub(crate) trait LevelBackend: MaybeSendSync {
    fn read_level(&self) -> impl Future<Output = Result<u8, BackendError>> + MaybeSend;
    /// Some(level) confirms both level and power. None means a plain
    /// MoveToLevel was ignored because the lamp was off under the radio lock.
    fn apply_level(
        &self,
        value: u8,
        transition_ds: u16,
        with_on_off: bool,
    ) -> impl Future<Output = Result<Option<u8>, BackendError>> + MaybeSend;
}

pub(crate) const LEVEL_CLUSTER: Cluster<'static> = level::FULL_CLUSTER
    .with_features(level::Feature::ON_OFF.bits())
    .with_attrs(|attr, _, _| {
        attr.is_system()
            || matches!(
                level::AttributeId::try_from(attr.id),
                Ok(level::AttributeId::CurrentLevel
                    | level::AttributeId::MinLevel
                    | level::AttributeId::MaxLevel)
            )
    })
    .with_cmds(|cmd, _, _| {
        cmd.id == level::CommandId::MoveToLevelWithOnOff as u32
            || cmd.id == level::CommandId::MoveToLevel as u32
    })
    .with_events(|_, _, _| false);

pub(crate) struct BridgeLevel<'a, B> {
    pub dataver: Dataver,
    pub backend: &'a B,
}

macro_rules! unsupported {
    ($($method:ident: $request:ident),* $(,)?) => {$(
        async fn $method(&self, _: impl InvokeContext, _: level::$request<'_>) -> Result<(), Error> {
            Err(ErrorCode::CommandNotFound.into())
        }
    )*};
}

impl<B: LevelBackend> level::ClusterAsyncHandler for BridgeLevel<'_, B> {
    const CLUSTER: Cluster<'static> = LEVEL_CLUSTER;
    fn dataver(&self) -> u32 {
        self.dataver.get()
    }
    fn dataver_changed(&self) {
        self.dataver.changed();
    }

    async fn current_level(&self, _: impl ReadContext) -> Result<Nullable<u8>, Error> {
        let value = with_timeout(TIMEOUT, self.backend.read_level())
            .await
            .map_err(|_| BackendError::Timeout)??;
        if value == 255 {
            return Err(BackendError::Unconfirmed.into());
        }
        Ok(Nullable::some(value))
    }
    async fn min_level(&self, _: impl ReadContext) -> Result<u8, Error> {
        Ok(1)
    }
    async fn max_level(&self, _: impl ReadContext) -> Result<u8, Error> {
        Ok(254)
    }
    async fn options(&self, _: impl ReadContext) -> Result<level::OptionsBitmap, Error> {
        Err(ErrorCode::AttributeNotFound.into())
    }
    async fn on_level(&self, _: impl ReadContext) -> Result<Nullable<u8>, Error> {
        Err(ErrorCode::AttributeNotFound.into())
    }
    async fn set_options(
        &self,
        _: impl WriteContext,
        _: level::OptionsBitmap,
    ) -> Result<(), Error> {
        Err(ErrorCode::AttributeNotFound.into())
    }
    async fn set_on_level(&self, _: impl WriteContext, _: Nullable<u8>) -> Result<(), Error> {
        Err(ErrorCode::AttributeNotFound.into())
    }
    async fn handle_move_to_level(
        &self,
        ctx: impl InvokeContext,
        request: level::MoveToLevelRequest<'_>,
    ) -> Result<(), Error> {
        self.apply(
            ctx,
            request.level()?,
            request.transition_time()?.into_option().unwrap_or(2),
            request.options_mask()?,
            request.options_override()?,
            false,
        )
        .await
    }
    async fn handle_move_to_level_with_on_off(
        &self,
        ctx: impl InvokeContext,
        request: level::MoveToLevelWithOnOffRequest<'_>,
    ) -> Result<(), Error> {
        self.apply(
            ctx,
            request.level()?,
            request.transition_time()?.into_option().unwrap_or(2),
            request.options_mask()?,
            request.options_override()?,
            true,
        )
        .await
    }
    unsupported! {
        handle_move: MoveRequest,
        handle_step: StepRequest,
        handle_stop: StopRequest,
        handle_move_with_on_off: MoveWithOnOffRequest,
        handle_step_with_on_off: StepWithOnOffRequest,
        handle_stop_with_on_off: StopWithOnOffRequest,
        handle_move_to_closest_frequency: MoveToClosestFrequencyRequest,
    }
}

impl<B: LevelBackend> BridgeLevel<'_, B> {
    async fn apply(
        &self,
        ctx: impl InvokeContext,
        target: u8,
        transition_ds: u16,
        mask: level::OptionsBitmap,
        overrides: level::OptionsBitmap,
        with_on_off: bool,
    ) -> Result<(), Error> {
        // Leave time for physical readback after settling. ExecuteIfOff is unsupported.
        if !(1..=254).contains(&target)
            || transition_ds > 10
            || !mask.is_empty()
            || !overrides.is_empty()
        {
            return Err(ErrorCode::ConstraintError.into());
        }
        let actual = with_timeout(
            TIMEOUT,
            self.backend.apply_level(target, transition_ds, with_on_off),
        )
        .await
        .map_err(|_| BackendError::Timeout)??;
        match actual {
            None if !with_on_off => Ok(()),
            Some(value) if value == target => {
                ctx.notify_own_endpoint_changed();
                Ok(())
            }
            _ => Err(BackendError::Unconfirmed.into()),
        }
    }
}
