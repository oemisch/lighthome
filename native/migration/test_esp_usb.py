"""Synthetic console contract checks; no serial device or credentials."""
import json
from pathlib import Path
import runpy
import unittest
from unittest.mock import Mock, patch

ADAPTER=runpy.run_path(str(Path(__file__).with_name('esp-usb.py')))
SPARE=ADAPTER['SPARE']
NETWORK=('0102030405060708','1112131415161718')
BASE={'lamps':[],'wheels':[]}
SESSION={'authorized':{'review':{'censusComplete':True,'controls':[],'offHub':[]}},'revision':'17','baseline':BASE,'network':list(NETWORK),'pending':1001,'previousJoin':None}
WATCH=[f'position={i} watch=0 baseline=0 phase=0 awaiting_readback=0 queued_wheel=0 route=0 queued=0' for i in range(1,17)]
DEVICE=('0x1234','2122232425262728')
LAMP={'peer':{'type':'zigbee','ieee':DEVICE[1]},'endpoint':1,'profile':'white'}


def lines(port,command):
    if command=='config-show':return ['config revision=17',json.dumps(BASE)]
    if command=='zigbee-watch-status':return WATCH
    raise AssertionError(command)


class TestAdapter(unittest.TestCase):
    def test_preflight_refuses_changed_revision_network_or_active_watch(self):
        with patch.dict(SPARE,{'preflight':Mock(return_value=NETWORK),'lines_for':lines,'ask':Mock()}):
            self.assertEqual(ADAPTER['preflight'](None,SESSION),NETWORK)
            with self.assertRaises(SPARE['Refused']):
                ADAPTER['preflight'](None,{**SESSION,'revision':'18'})
            with self.assertRaises(SPARE['Refused']):
                ADAPTER['preflight'](None,{**SESSION,'network':['3132333435363738',NETWORK[1]]})
            with patch.dict(SPARE,{'lines_for':lambda port,cmd:lines(port,cmd)[:-1] if cmd=='zigbee-watch-status' else lines(port,cmd)}):
                with self.assertRaises(SPARE['Refused']): ADAPTER['preflight'](None,SESSION)

    def test_enrollment_reuses_helpers_and_recovery_never_opens_window(self):
        ask=Mock(return_value={2:None,3:'empty'})
        admission=Mock(return_value=DEVICE)
        last=Mock(return_value=DEVICE)
        inspect=Mock(return_value=LAMP)
        with patch.dict(SPARE,{'preflight':Mock(return_value=NETWORK),'lines_for':lines,'ask':ask,'admit':admission,'last':last,'inspect':inspect}):
            with self.assertRaises(SPARE['Refused']):
                ADAPTER['pair'](None,{**SESSION,'authorized':None},NETWORK,False)
            admission.assert_not_called()
            self.assertEqual(ADAPTER['pair'](None,SESSION,NETWORK,False),{'network':list(NETWORK),'lamp':LAMP})
            admission.assert_called_once()
            admission.reset_mock()
            self.assertEqual(ADAPTER['pair'](None,SESSION,NETWORK,True),{'network':list(NETWORK),'lamp':LAMP})
            admission.assert_not_called()
            with self.assertRaises(SPARE['Refused']): ADAPTER['pair'](None,{**SESSION,'previousJoin':DEVICE[1]},NETWORK,True)
            admission.assert_not_called()
            # If another maintenance window appeared, no new admission.
            ask.return_value={2:DEVICE[1],3:None}
            with self.assertRaises(SPARE['Refused']): ADAPTER['pair'](None,SESSION,NETWORK,False)
            admission.assert_not_called()


if __name__=='__main__':unittest.main()
