"""Private, USB-authorized phone invitations for an existing LightHome controller."""
import argparse
import os
from pathlib import Path
import socket
import subprocess
import time
import serial
from console_sync import configure_console, synchronize_console, PROMPT
from phone_invite import Invite

def expect(port, token, timeout=12):
    data = bytearray()
    until = time.monotonic() + timeout
    while time.monotonic() < until and len(data) < 32768:
        data.extend(port.read(min(1024,port.in_waiting or 1)))
        if b'ESP-ROM:' in data or b'Guru Meditation' in data:
            raise RuntimeError("Unexpected restart")
        if token in data:
            return bytes(data)
        if PROMPT in data:
            break
    raise RuntimeError("ESP did not accept the requested step")

def command(port, cmd):
    port.write(cmd.encode('ascii') + b'\r')
    return expect(port, PROMPT)

def configure(path, esp, invitation):
    port = serial.Serial(None, 115200, timeout=.1, write_timeout=3, exclusive=True)
    configure_console(port, path)
    with port:
        synchronize_console(port, idle_confirmed=True)
        status = command(port,'mobile-status')
        if ('mobile_ipv4='+esp).encode() not in status.splitlines():
            raise RuntimeError('USB and Wi-Fi addresses do not match')
        if b'mobile_persistent=1' in status and b'mobile_listening=1 mobile_armed=1 port=8445 wifi_ready=1 clock_valid=1' in status:
            return
        if b'mobile_listening=1' in status:
            if b'port=8445 ' not in status:
                raise RuntimeError('Another mobile service is active')
            command(port,'mobile-stop')
        port.write(f'mobile-remember {int(time.time())}\r'.encode())
        for label, blob in [('server certificate', invitation.server_der),
                            ('admin client CA certificate', invitation.ca_der),
                            ('server private key', invitation.key_der)]:
            prompt = f'Mobile {label} DER hex (hidden; Ctrl-C cancels): '.encode()
            expect(port,prompt)
            data = blob.hex().encode() + b'\r'
            for offset in range(0,len(data),48):
                port.write(data[offset:offset+48])
                time.sleep(.015)
        if b'started on port 8445' not in expect(port,PROMPT):
            raise RuntimeError('ESP could not start the phone listener')
        status = command(port,'mobile-status')
        if b'mobile_listening=1 mobile_armed=1 port=8445 wifi_ready=1 clock_valid=1' not in status:
            raise RuntimeError('Phone endpoint unavailable')

def local_address(esp):
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.connect((esp,8445))
        return sock.getsockname()[0]

def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('usb')
    parser.add_argument('esp')
    parser.add_argument('directory',type=Path)
    parser.add_argument('renderer',type=Path)
    parser.add_argument('--listen-only',action='store_true')
    args = parser.parse_args()
    os.umask(0o077)
    invitation = Invite(local_address(args.esp),args.esp,args.directory)
    configure(args.usb,args.esp,invitation)
    print("LightHome · ESP-Zugang eingerichtet",flush=True)
    if not args.listen_only:
        try:
            subprocess.run([args.renderer],input=invitation.start().encode()+b'\n',check=True,timeout=125)
        finally:
            invitation.close()

if __name__ == '__main__':
    main()
