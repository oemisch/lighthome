"""Run the same six clean firmware workers without requiring a simulator."""
import base64
import http.client
import json
from pathlib import Path
import ssl
import os
import socket
import time
import subprocess
import sys
import tempfile
from cryptography import x509
from cryptography.hazmat.primitives import hashes, serialization as ser
from cryptography.hazmat.primitives.asymmetric import ec
from cryptography.x509.oid import NameOID


def test_reboot():
    child = subprocess.Popen([sys.executable, '-u', str(Path(__file__).with_name('hub_fixture.py'))],
                             stdout=subprocess.PIPE, text=True, env=dict(os.environ, LH_TEST_ROAM='1'))
    try:
        port = int(child.stdout.readline())
        host = '127.0.0.1'
        control = http.client.HTTPConnection(host, port, timeout=15)
        control.request('GET', '/fixture')
        info = json.load(control.getresponse())
        control.close()
        _, name, setup, pin, token = info['label'].split(':')
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
        context.load_verify_locations(cadata=base64.b64decode(info['root']))

        def exchange(port, method, path, body=b'', headers=None, address=host):
            # A discovery result only changes the dial address. The TLS
            # name and leaf pin always come from the physical label.
            request = http.client.HTTPSConnection(name, int(port), context=context, timeout=15)
            until = time.monotonic() + 10
            while True:
                try:
                    raw = socket.create_connection((address, int(port)), timeout=15)
                    break
                except ConnectionRefusedError:
                    if address != '::1' or time.monotonic() >= until:
                        raise
                    time.sleep(0.1)
            request.sock = context.wrap_socket(raw, server_hostname=name)
            assert request.sock.getpeercert(binary_form=True) == base64.b64decode(pin)
            request.request(method, path, body=body, headers=headers or {})
            response = request.getresponse()
            result = response.status, response.read()
            request.close()
            return result

        phone = ec.generate_private_key(ec.SECP256R1())
        csr = x509.CertificateSigningRequestBuilder().subject_name(x509.Name([
            x509.NameAttribute(NameOID.COMMON_NAME, 'Test')])).sign(
                phone, hashes.SHA256()).public_bytes(ser.Encoding.DER)
        for expected in [503, 200]:
            status, leaf = exchange(setup, 'POST', '/setup/claim', csr, {'Authorization': 'Bearer '+token})
            assert status == expected
        with tempfile.TemporaryDirectory() as folder:
            cert, key = Path(folder)/'leaf', Path(folder)/'key'
            cert.write_bytes(x509.load_der_x509_certificate(leaf).public_bytes(ser.Encoding.PEM))
            key.write_bytes(phone.private_bytes(ser.Encoding.PEM, ser.PrivateFormat.PKCS8, ser.NoEncryption()))
            context.load_cert_chain(cert, key)
        for expected in [503, 204]:
            assert exchange(info['admin'], 'POST', '/setup/confirm')[0] == expected
        for address in [host, '::1']:
            status, data = exchange(info['admin'], 'GET', '/v1/config', address=address)
            assert status == 200 and json.loads(data)['revision'] == '8'
        assert child.wait(timeout=15) == 0
    finally:
        if child.poll() is None:
            child.terminate()
            child.wait(timeout=10)
        print(child.stdout.read(), end='')


if __name__ == '__main__':
    test_reboot()
