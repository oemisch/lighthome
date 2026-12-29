#!/usr/bin/env python3
"""Adapter for the existing stopped-controller ESP maintenance console.
No alternate Zigbee stack; no stop, apply, restart, or network formation.
"""
import argparse
import contextlib
import json
from pathlib import Path
import runpy
import re
import sys

sys.dont_write_bytecode = True
ESP = Path(__file__).resolve().parents[1] / 'esp32'
sys.path.insert(0, str(ESP))
SPARE = runpy.run_path(str(ESP / 'zigbee-spare.py'))
TRANSFER = SPARE['TRANSFER']
require = SPARE['require']


def preflight(port, session):
    network = SPARE['preflight'](port)
    lines = SPARE['lines_for'](port, 'config-show')
    require(lines.count(f"config revision={session['revision']}") == 1,
            'ESP configuration revision changed.')
    records = [line for line in lines if line.lstrip().startswith('{')]
    require(len(records) == 1 and SPARE['topology'](records[0]) == session['baseline'],
            'ESP topology changed.')
    SPARE['ask'](port,'config-plan-status',r'config_plan=(?:none|expired; replan)')
    watch_lines=SPARE['lines_for'](port,'zigbee-watch-status')
    rows=[match for line in watch_lines if (match:=re.fullmatch(r'position=(\d+) watch=0 baseline=\d+ phase=\d+ awaiting_readback=0 queued_wheel=0 route=0 queued=\d+',line))]
    require(len(rows)==16 and {int(row[1]) for row in rows}==set(range(1,17)),
            'A Zigbee watch or route may still be active.')
    require(session['network'] is None or list(network) == session['network'],
            'Zigbee network changed.')
    return network


def close_admission(port):
    SPARE['ask'](port,'zigbee-close','close join window: ESP_OK')


def prior_join(port):
    result=SPARE['ask'](port,'zigbee-join-result',SPARE['ONE']+r'|join_result=(empty|unresolved|ambiguous)')
    require(result[3] in (None,'empty'), 'Prior join not resolved; inspect the board before migration.')
    return result[2]


def pair(port, session, network, recover):
    require(session['pending'] is not None, 'No pending device.')
    if recover:
        # Never open another window after an uncertain physical reset.
        close_admission(port)
        device = SPARE['last'](port)
        require(device and device[1] != session['previousJoin'],
                'No new unambiguous admission result to recover.')
    else:
        review=(session.get('authorized') or {}).get('review',{})
        require(review.get('censusComplete') is True and review.get('controls')==[] and
                review.get('offHub')==[], 'USB admission requires a reviewed inventory without controls.')
        require(prior_join(port)==session['previousJoin'], 'Another admission occurred. Do not reset a device.')
        device = SPARE['admit'](port)
        require(device and device[1] != session['previousJoin'],
                'No new unambiguous admission result.')
    lamp = SPARE['inspect'](port,network,device)
    require(preflight(port,session)==network, 'ESP changed during pairing.')
    return {'network':list(network),'lamp':lamp}


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('mode',choices=['check','pair','recover','plan'])
    parser.add_argument('serial_port')
    parser.add_argument('session',type=Path)
    parser.add_argument('--console-idle',required=True,action='store_true')
    parser.add_argument('--candidate',type=Path)
    args=parser.parse_args()
    session=json.loads(args.session.read_text(encoding='utf-8'))
    import serial
    port=serial.Serial(port=None,baudrate=115200,timeout=.1,write_timeout=3,exclusive=True)
    SPARE['configure_console'](port,args.serial_port)
    with port, contextlib.redirect_stdout(sys.stderr):
        SPARE['synchronize_console'](port,True)
        network=preflight(port,session)
        if args.mode=='check':
            # Refuse an ambiguous prior console state rather than treating it
            # as a successful join. A fresh explicit window resets the ledger.
            reply={'network':list(network),'previousJoin':prior_join(port)}
        elif args.mode in ('pair','recover'):
            reply=pair(port,session,network,args.mode=='recover')
        else:
            require(args.candidate is not None and session['pending'] is None and session['network']==list(network), 'Missing candidate or network evidence.')
            raw=TRANSFER['pack'](args.candidate.read_bytes())
            rev,changed,summary,effective,digest=TRANSFER['stage'](port,raw,True)
            require(str(rev)==session['revision'] and changed and summary.endswith('diff.colorProfile=0'), 'Unexpected plan revision or color-profile change; do not apply.')
            reply={'revision':str(rev),'summary':summary,'effective':json.loads(effective.split('=',1)[1]),'digest':digest}
    print(json.dumps(reply,separators=(',',':')))


if __name__=='__main__':
    try:
        main()
    except (Exception,KeyboardInterrupt):
        # Never forward arbitrary serial payloads or stack traces to a log.
        sys.exit('ESP operation not verified. Do not retry/reset another device. Inspect the console, admission window and configuration first.')
