//! Matter color readback. The active mode determines which values are current.
//! An XY or hue/saturation report never confirms a stored color temperature.
use super::*;
use crate::{
    Command,
    matter_rgb_policy::{Active, Mode as ActiveMode, Report},
};
use color_control::{ColorCapabilitiesBitmap as Cap, ColorModeEnum as Mode};
use rs_matter::im::{AttrPath, GenericPath, ImClient};

unsafe extern "C" {
    fn lh_matter_rgb_report(
        on: bool,
        level: u8,
        mode: u8,
        first: u16,
        second: u16,
        min: u16,
        max: u16,
    );
}

#[derive(Clone, Copy)]
pub(super) struct Sample {
    pub(super) reading: Reading,
    active: Active,
    capabilities: Cap,
    min: u16,
    max: u16,
}

impl Sample {
    pub(super) fn values(self) -> (u8,u16,u16) {
        let (mode, first, second) = match self.active {
            Active::Xy(x, y) => (Mode::CurrentXAndCurrentY, x, y),
            Active::HueSaturation(h, s) => (
                Mode::CurrentHueAndCurrentSaturation,
                u16::from(h),
                u16::from(s),
            ),
            Active::Temperature(mired) => (Mode::ColorTemperatureMireds, mired, 0),
        };
        (mode as u8,first,second)
    }

    pub(super) fn report(self) {
        let (mode,first,second)=self.values();
        unsafe {
            lh_matter_rgb_report(
                self.reading.on,
                self.reading.level,
                mode,
                first,
                second,
                self.min,
                self.max,
            )
        }
    }

    pub(super) fn confirms(&self, command: Command) -> bool {
        self.active.confirms(
            command,
            self.reading.on,
            self.reading.level,
            self.capabilities.contains(Cap::XY),
        )
    }

    pub(super) async fn write<C: Crypto>(
        &self,
        matter: &Matter<'_>,
        crypto: &C,
        session: u32,
        ep: u16,
        command: Command,
    ) -> Result<(), Error> {
        let Command::Rgb(rgb) = command else {
            if let Command::Temperature(value) = command {
                if self.min == 0 || !(self.min..=self.max).contains(&value) {
                    return Err(ErrorCode::InvalidAction.into());
                }
            }
            return write_white(matter, crypto, session, ep, command).await;
        };
        let client =
            Exchange::initiate_for_session(matter.transport(), crypto, session)?.color_control();
        let options = color_control::OptionsBitmap::empty();
        match Active::target(rgb, self.capabilities.contains(Cap::XY)) {
            Active::Xy(x, y) => {
                client
                    .move_to_color(ep, |request| {
                        request
                            .color_x(x)?
                            .color_y(y)?
                            .transition_time(0)?
                            .options_mask(options)?
                            .options_override(options)?
                            .end()
                    })
                    .await
            }
            Active::HueSaturation(h, s) => {
                client
                    .move_to_hue_and_saturation(ep, |request| {
                        request
                            .hue(h)?
                            .saturation(s)?
                            .transition_time(0)?
                            .options_mask(options)?
                            .options_override(options)?
                            .end()
                    })
                    .await
            }
            Active::Temperature(_) => Err(ErrorCode::InvalidAction.into()),
        }
    }
}

pub(super) async fn read<C: Crypto>(
    matter: &Matter<'_>,
    crypto: &C,
    session: u32,
    ep: u16,
) -> Result<Sample, Error> {
    refresh(matter, crypto, session, ep, None).await
}

// Previous samples are valid only for the same endpoint and CASE session.
// Cache fixed capabilities and physical limits, never the active channels.
pub(super) async fn refresh<C: Crypto>(
    matter: &Matter<'_>,
    crypto: &C,
    session: u32,
    ep: u16,
    previous: Option<Sample>,
) -> Result<Sample, Error> {
    let exchange = || Exchange::initiate_for_session(matter.transport(), crypto, session);
    let (capabilities, min, max) = if let Some(sample) = previous {
        (sample.capabilities, sample.min, sample.max)
    } else {
        let caps = exchange()?
            .color_control()
            .color_capabilities_read(ep)
            .await?;
        if !caps.intersects(Cap::XY | Cap::HUE_SATURATION) {
            return Err(ErrorCode::InvalidData.into());
        }
        if caps.contains(Cap::COLOR_TEMPERATURE) {
            let min = exchange()?
                .color_control()
                .color_temp_physical_min_mireds_read(ep)
                .await?;
            let max = exchange()?
                .color_control()
                .color_temp_physical_max_mireds_read(ep)
                .await?;
            if min == 0 || max < min || max > 65279 {
                return Err(ErrorCode::InvalidData.into());
            }
            (caps, min, max)
        } else {
            (caps, 0, 0)
        }
    };
    let path =
        |cluster, attr| AttrPath::from_gp(&GenericPath::new(Some(ep), Some(cluster), Some(attr)));
    let mut paths = alloc::vec![path(6, 0), path(8, 0), path(0x0300, 8)];
    if capabilities.contains(Cap::XY) {
        paths.extend([path(0x0300, 3), path(0x0300, 4)]);
    }
    if capabilities.contains(Cap::HUE_SATURATION) {
        paths.extend([path(0x0300, 0), path(0x0300, 1)]);
    }
    if capabilities.contains(Cap::COLOR_TEMPERATURE) {
        paths.push(path(0x0300, 7));
    }
    let mut chunk = exchange()?
        .read_with(|request| {
            request
                .attr_requests_from(&paths)?
                .fabric_filtered(true)?
                .end()
        })
        .await?;
    let (mut on, mut level, mut mode) = (None, None, None);
    let (mut x, mut y, mut hue, mut saturation, mut temperature) = (None, None, None, None, None);
    loop {
        {
            let response = chunk.response()?;
            macro_rules! read_attr {
                ($slot:ident,$ty:ty,$cluster:expr,$attr:expr) => {
                    for (endpoint, value) in response.attrs::<$ty>($cluster, $attr) {
                        if endpoint == ep && $slot.replace(value?).is_some() {
                            return Err(ErrorCode::InvalidData.into());
                        }
                    }
                };
            }
            read_attr!(on, bool, 6, 0);
            read_attr!(level, Nullable<u8>, 8, 0);
            read_attr!(mode, Mode, 0x0300, 8);
            read_attr!(x, u16, 0x0300, 3);
            read_attr!(y, u16, 0x0300, 4);
            read_attr!(hue, u8, 0x0300, 0);
            read_attr!(saturation, u8, 0x0300, 1);
            read_attr!(temperature, u16, 0x0300, 7);
        }
        match chunk.complete().await? {
            Some(next) => chunk = next,
            None => break,
        }
    }
    let report = Report {
        on,
        level: level.and_then(|v| v.into_option()),
        mode: match mode {
            Some(Mode::CurrentXAndCurrentY) if capabilities.contains(Cap::XY) => {
                Some(ActiveMode::Xy)
            }
            Some(Mode::CurrentHueAndCurrentSaturation)
                if capabilities.contains(Cap::HUE_SATURATION) =>
            {
                Some(ActiveMode::HueSaturation)
            }
            Some(Mode::ColorTemperatureMireds) if capabilities.contains(Cap::COLOR_TEMPERATURE) => {
                Some(ActiveMode::Temperature)
            }
            _ => None,
        },
        xy: x.zip(y),
        hs: hue.zip(saturation),
        temperature,
    };
    let (on, level, active) = report.validate(min, max).ok_or(ErrorCode::InvalidData)?;
    let profile = active.profile(min, max);
    Ok(Sample {
        reading: Reading { on, level, profile },
        active,
        capabilities,
        min,
        max,
    })
}
