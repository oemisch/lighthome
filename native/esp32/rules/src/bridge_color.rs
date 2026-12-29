//! Bridge ColorControl for verified XY and color-temperature profiles.
use crate::bridge_color_policy::{Reading, Target};
use crate::bridge_onoff::BackendError;
use core::future::Future;
use embassy_time::{Duration, with_timeout};
use rs_matter::{
    dm::{
        Cluster, Dataver, InvokeContext, ReadContext, WriteContext,
        clusters::decl::color_control as color,
    },
    error::{Error, ErrorCode},
    tlv::Nullable,
    utils::sync::{MaybeSend, MaybeSendSync},
};

pub(crate) trait ColorBackend: MaybeSendSync {
    fn read_color(&self) -> impl Future<Output = Result<Reading, BackendError>> + MaybeSend;
    /// Return the confirmed active target only after power and mode checks.
    fn apply_color(
        &self,
        target: Target,
        transition_ds: u16,
    ) -> impl Future<Output = Result<Target, BackendError>> + MaybeSend;
}
const TIMEOUT: Duration = Duration::from_secs(5);
const XY: u32 = color::Feature::XY.bits();
const CT: u32 = color::Feature::COLOR_TEMPERATURE.bits();
pub(crate) const COLOR_CLUSTER: Cluster<'static> = color::FULL_CLUSTER
    .with_features(XY | CT)
    .with_attrs(|attr, _, features| {
        attr.is_system()
            || match color::AttributeId::try_from(attr.id) {
                Ok(color::AttributeId::CurrentX | color::AttributeId::CurrentY) => {
                    features & XY != 0
                }
                Ok(
                    color::AttributeId::ColorTemperatureMireds
                    | color::AttributeId::ColorTempPhysicalMinMireds
                    | color::AttributeId::ColorTempPhysicalMaxMireds,
                ) => features & CT != 0,
                Ok(
                    color::AttributeId::RemainingTime
                    | color::AttributeId::ColorMode
                    | color::AttributeId::EnhancedColorMode
                    | color::AttributeId::ColorCapabilities
                    | color::AttributeId::NumberOfPrimaries,
                ) => true,
                _ => false,
            }
    })
    .with_cmds(|cmd, _, features| {
        (features & XY != 0 && cmd.id == color::CommandId::MoveToColor as u32)
            || (features & CT != 0 && cmd.id == color::CommandId::MoveToColorTemperature as u32)
    })
    .with_events(|_, _, _| false);
pub(crate) const WHITE_CLUSTER: Cluster<'static> = COLOR_CLUSTER.with_features(CT);
pub(crate) const XY_CLUSTER: Cluster<'static> = COLOR_CLUSTER.with_features(XY);

pub(crate) struct BridgeColor<'a, B> {
    pub dataver: Dataver,
    pub backend: &'a B,
    pub xy: bool,
    pub ct: bool,
}
impl<B: ColorBackend> BridgeColor<'_, B> {
    async fn reading(&self) -> Result<Reading, Error> {
        let r = with_timeout(TIMEOUT, self.backend.read_color())
            .await
            .map_err(|_| BackendError::Timeout)??;
        if r.active(self.xy).is_none() || r.supports_ct() != self.ct {
            return Err(BackendError::Unconfirmed.into());
        }
        Ok(r)
    }
    async fn apply(
        &self,
        ctx: impl InvokeContext,
        target: Target,
        transition: u16,
    ) -> Result<(), Error> {
        if transition > 10 {
            return Err(ErrorCode::ConstraintError.into());
        }
        let apply = async {
            let r = self.reading().await?;
            if !r.accepts(target, self.xy) {
                return Err(ErrorCode::ConstraintError.into());
            }
            if !r.on {
                return Ok::<_, Error>(false);
            }
            if self.backend.apply_color(target, transition).await? != target {
                return Err(BackendError::Unconfirmed.into());
            }
            Ok(true)
        };
        if with_timeout(TIMEOUT, apply)
            .await
            .map_err(|_| BackendError::Timeout)??
        {
            ctx.notify_own_cluster_changed();
        }
        Ok(())
    }
}
macro_rules! unsupported {
    ($($method:ident: $request:ident),* $(,)?) => {$(
        async fn $method(&self, _: impl InvokeContext, _: color::$request<'_>) -> Result<(), Error> {
            Err(ErrorCode::CommandNotFound.into())
        }
    )*};
}
impl<B: ColorBackend> color::ClusterAsyncHandler for BridgeColor<'_, B> {
    const CLUSTER: Cluster<'static> = COLOR_CLUSTER;
    fn dataver(&self) -> u32 {
        self.dataver.get()
    }
    fn dataver_changed(&self) {
        self.dataver.changed();
    }
    async fn remaining_time(&self, _: impl ReadContext) -> Result<u16, Error> {
        // The backend waits for a settled observation while a write is in
        // flight. Only a fresh confirmed sample can report zero remaining.
        self.reading().await?;
        Ok(0)
    }
    async fn color_mode(&self, _: impl ReadContext) -> Result<color::ColorModeEnum, Error> {
        Ok(if self.reading().await?.mode == 1 {
            color::ColorModeEnum::CurrentXAndCurrentY
        } else {
            color::ColorModeEnum::ColorTemperatureMireds
        })
    }
    async fn enhanced_color_mode(
        &self,
        _: impl ReadContext,
    ) -> Result<color::EnhancedColorModeEnum, Error> {
        Ok(if self.reading().await?.mode == 1 {
            color::EnhancedColorModeEnum::CurrentXAndCurrentY
        } else {
            color::EnhancedColorModeEnum::ColorTemperatureMireds
        })
    }
    async fn color_capabilities(
        &self,
        _: impl ReadContext,
    ) -> Result<color::ColorCapabilitiesBitmap, Error> {
        let mut caps = color::ColorCapabilitiesBitmap::empty();
        if self.xy {
            caps |= color::ColorCapabilitiesBitmap::XY;
        }
        if self.ct {
            caps |= color::ColorCapabilitiesBitmap::COLOR_TEMPERATURE;
        }
        Ok(caps)
    }
    async fn number_of_primaries(&self, _: impl ReadContext) -> Result<Nullable<u8>, Error> {
        Ok(Nullable::some(0))
    }
    async fn options(&self, _: impl ReadContext) -> Result<color::OptionsBitmap, Error> {
        Err(ErrorCode::AttributeNotFound.into())
    }
    async fn set_options(
        &self,
        _: impl WriteContext,
        _: color::OptionsBitmap,
    ) -> Result<(), Error> {
        Err(ErrorCode::AttributeNotFound.into())
    }
    async fn current_x(&self, _: impl ReadContext) -> Result<u16, Error> {
        Ok(self.reading().await?.x)
    }
    async fn current_y(&self, _: impl ReadContext) -> Result<u16, Error> {
        Ok(self.reading().await?.y)
    }
    async fn color_temperature_mireds(&self, _: impl ReadContext) -> Result<u16, Error> {
        Ok(self.reading().await?.mired)
    }
    async fn color_temp_physical_min_mireds(&self, _: impl ReadContext) -> Result<u16, Error> {
        Ok(self.reading().await?.min)
    }
    async fn color_temp_physical_max_mireds(&self, _: impl ReadContext) -> Result<u16, Error> {
        Ok(self.reading().await?.max)
    }
    async fn handle_move_to_color_temperature(
        &self,
        ctx: impl InvokeContext,
        request: color::MoveToColorTemperatureRequest<'_>,
    ) -> Result<(), Error> {
        if !request.options_mask()?.is_empty() || !request.options_override()?.is_empty() {
            return Err(ErrorCode::ConstraintError.into());
        }
        self.apply(
            ctx,
            Target::Temperature(request.color_temperature_mireds()?),
            request.transition_time()?,
        )
        .await
    }
    async fn handle_move_to_color(
        &self,
        ctx: impl InvokeContext,
        request: color::MoveToColorRequest<'_>,
    ) -> Result<(), Error> {
        if !request.options_mask()?.is_empty() || !request.options_override()?.is_empty() {
            return Err(ErrorCode::ConstraintError.into());
        }
        self.apply(
            ctx,
            Target::Xy(request.color_x()?, request.color_y()?),
            request.transition_time()?,
        )
        .await
    }
    unsupported! {
    handle_move_to_hue: MoveToHueRequest,
    handle_move_hue: MoveHueRequest,
    handle_step_hue: StepHueRequest,
    handle_move_to_saturation: MoveToSaturationRequest,
    handle_move_saturation: MoveSaturationRequest,
    handle_step_saturation: StepSaturationRequest,
    handle_move_to_hue_and_saturation: MoveToHueAndSaturationRequest,
    handle_move_color: MoveColorRequest,
    handle_step_color: StepColorRequest,
    handle_enhanced_move_to_hue: EnhancedMoveToHueRequest,
    handle_enhanced_move_hue: EnhancedMoveHueRequest,
    handle_enhanced_step_hue: EnhancedStepHueRequest,
    handle_enhanced_move_to_hue_and_saturation: EnhancedMoveToHueAndSaturationRequest,
    handle_color_loop_set: ColorLoopSetRequest,
    handle_stop_move_step: StopMoveStepRequest,
    handle_move_color_temperature: MoveColorTemperatureRequest,
    handle_step_color_temperature: StepColorTemperatureRequest,
    }
}
