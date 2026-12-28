//! Secret-safe setup payload parsing using the pinned Matter pairing API.
//! Manual short discriminator is never mistaken for a full discriminator.
#![allow(dead_code)]
use rs_matter::{
    crypto::CryptoSensitive,
    error::{Error,ErrorCode},
    pairing::{BasicCommData,DiscoveryCapabilities,qr::{QrPayload,CommFlowType,no_optional_data}},
    transport::network::mdns::CommissionableFilter,
};

#[derive(Clone, Copy, PartialEq, Eq)]
pub(crate) enum SetupTransport {
    OnNetwork,
    Bluetooth,
}

pub(crate) struct Onboarding {
    transport: SetupTransport,
    pin:CryptoSensitive<4>,
    filter:CommissionableFilter,
    expected:Option<(u16,u16)>,
}
impl Onboarding {
    pub(crate) fn parse(text:&str)->Result<Self,Error>{
        Self::parse_for(text, SetupTransport::OnNetwork)
    }

    pub(crate) fn parse_for(text: &str, transport: SetupTransport) -> Result<Self, Error> {
        if text.is_empty()||text.len()>255{return Err(ErrorCode::InvalidData.into());}
        let (pin,mut filter,expected)=if text.starts_with("MT:"){
            let mut scratch=CryptoSensitive::<256>::new();
            let qr=QrPayload::parse(text,scratch.access_mut())?;
            let required = match transport {
                SetupTransport::OnNetwork => DiscoveryCapabilities::IP,
                SetupTransport::Bluetooth => DiscoveryCapabilities::BLE,
            };
            if qr.version()!=0||qr.comm_flow()!=CommFlowType::Standard||
                !qr.discovery_capabilities().contains(required){
                return Err(ErrorCode::InvalidData.into());
            }
            let expected=match (qr.vid(),qr.pid()){
                (0,0)=>None,
                (v,p) if v!=0&&p!=0=>Some((v,p)),
                _=>return Err(ErrorCode::InvalidData.into()),
            };
            (qr.passcode(),CommissionableFilter::for_qr_code(&qr),expected)
        }else{
            let code=QrPayload::parse_pairing_code(text)?;
            // 21-digit code needs an additional user-intent/custom-flow
            // decision; do not silently treat it as standard.
            if code.comm_flow()!=Some(CommFlowType::Standard){return Err(ErrorCode::InvalidData.into());}
            (code.passcode(),CommissionableFilter::for_pairing_code(&code),None)
        };
        // The parsing APIs verify encoding, but their callers must also
        // reject forbidden setup PINs and invalid VID/PID combinations.
        let (vid,pid)=expected.unwrap_or((0,0));
        let capability = match transport {
            SetupTransport::OnNetwork => DiscoveryCapabilities::IP,
            SetupTransport::Bluetooth => DiscoveryCapabilities::BLE,
        };
        let check=QrPayload::new(capability,CommFlowType::Standard,
            BasicCommData{password:pin.to_le_bytes().into(),discriminator:0},
            vid,pid,"",no_optional_data);
        if !check.is_valid(){return Err(ErrorCode::InvalidData.into());}
        filter.commissioning_mode_only=true;
        let mut secret=CryptoSensitive::new();
        secret.access_mut().copy_from_slice(&pin.to_le_bytes());
        Ok(Self{transport,pin:secret,filter,expected})
    }
    pub(crate) fn transport(&self) -> SetupTransport { self.transport }
    pub(crate) fn passcode(&self)->u32{u32::from_le_bytes(*self.pin.access())}
    pub(crate) fn filter(&self)->&CommissionableFilter{&self.filter}
    pub(crate) fn matches_device(&self,vid:u16,pid:u16)->bool{
        self.expected.is_none_or(|expected|expected==(vid,pid))
    }
    /// Only call from the serial console owner, not a radio/background task.
    /// No setup code is accepted from a command argument or written to NVS.
    #[cfg(feature="matter-firmware")]
    pub(crate) fn prompt()->Result<Self,Error>{
        Self::prompt_for(SetupTransport::OnNetwork)
    }

    #[cfg(feature="matter-firmware")]
    pub(crate) fn prompt_for(transport: SetupTransport) -> Result<Self, Error> {
        unsafe extern "C" {
            fn lh_hidden_input(prompt:*const core::ffi::c_char,out:*mut core::ffi::c_char,capacity:usize)->bool;
        }
        let mut input=CryptoSensitive::<256>::new();
        if !unsafe{lh_hidden_input(c"Matter setup code".as_ptr(),input.access_mut().as_mut_ptr().cast(),256)}{
            return Err(ErrorCode::Cancelled.into());
        }
        let bytes=input.access();
        let len=bytes.iter().position(|b|*b==0).ok_or(ErrorCode::InvalidData)?;
        Self::parse_for(core::str::from_utf8(&bytes[..len]).map_err(|_|ErrorCode::InvalidData)?, transport)
    }
}

#[cfg(test)]
mod tests{
    use super::*;
    use rs_matter::crypto::{test_only_crypto,Crypto,Rng};
    #[test]
    fn short_and_full_discriminators_are_distinct(){
        let crypto=test_only_crypto();
        let data=loop{
            let pin=crypto.rand().unwrap().next_u32()%99_999_998+1;
            let data=BasicCommData{password:pin.to_le_bytes().into(),discriminator:0xabc};
            if QrPayload::new(DiscoveryCapabilities::IP,CommFlowType::Standard,data.clone(),0,0,"",no_optional_data).is_valid(){break data;}
        };
        // Generate synthetic code only in memory. Assertions never display it.
        let manual=data.compute_pairing_code();
        let short=Onboarding::parse(&manual).unwrap();
        assert_eq!(short.filter().short_discriminator,Some(0xa));
        assert!(short.filter().discriminator.is_none());
        assert!(short.filter().commissioning_mode_only);
        let mut buf=CryptoSensitive::<64>::new();
        let qr=QrPayload::new(DiscoveryCapabilities::IP,CommFlowType::Standard,data.clone(),123,456,"",no_optional_data);
        let (text,_)=qr.as_str(buf.access_mut()).unwrap();
        let full=Onboarding::parse(text).unwrap();
        assert_eq!(full.filter().discriminator,Some(0xabc));
        assert!(full.filter().short_discriminator.is_none());
        assert!(full.matches_device(123,456));
        assert!(!full.matches_device(123,457));
        assert!(short.passcode()==full.passcode());
        assert!(Onboarding::parse("not a setup code").is_err());
        assert!(Onboarding::parse_for(text, SetupTransport::Bluetooth).is_err());
        let qr=QrPayload::new(DiscoveryCapabilities::BLE,CommFlowType::Standard,data,123,456,"",no_optional_data);
        let (text,_)=qr.as_str(buf.access_mut()).unwrap();
        assert!(Onboarding::parse(text).is_err());
        let ble=Onboarding::parse_for(text, SetupTransport::Bluetooth).unwrap();
        assert!(ble.transport() == SetupTransport::Bluetooth);
        assert!(ble.matches_device(123,456));
        assert!(ble.passcode()==short.passcode());
        assert!(Onboarding::parse_for(&manual,SetupTransport::Bluetooth).is_ok());
    }
}
