"""Loopback only. Generate ephemeral credentials in memory, never print the label."""
import base64
import ctypes as ct
import hashlib
import http.server
import json
import pathlib
import secrets
import ssl
import shutil
import subprocess
import tempfile
import threading
import time

from cryptography import x509
from cryptography.x509.oid import NameOID,ExtendedKeyUsageOID as EKU
from cryptography.hazmat.primitives import hashes,serialization as ser
from cryptography.hazmat.primitives.asymmetric import ec
from cryptography.hazmat.primitives.serialization import pkcs12
from ipaddress import ip_address
from datetime import datetime,timedelta,timezone
def create(address,password):
    if not password or len(password)<12: raise ValueError('A protected client archive is required')
    def issue(name,issuer=None,server=False):
        k=ec.generate_private_key(ec.SECP256R1())
        subject=x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, 'LightHome '+name)])
        now=datetime.now(timezone.utc)
        ca=issuer is None
        signer,parent=(k,subject) if ca else (issuer[0],issuer[1].subject)
        c=(x509.CertificateBuilder().subject_name(subject).issuer_name(parent).public_key(k.public_key())
           .serial_number(x509.random_serial_number()).not_valid_before(now-timedelta(minutes=5)).not_valid_after(now+timedelta(days=30))
           .add_extension(x509.BasicConstraints(ca=ca,path_length=0 if ca else None),True)
           .add_extension(x509.SubjectKeyIdentifier.from_public_key(k.public_key()),False)
           .add_extension(x509.AuthorityKeyIdentifier.from_issuer_public_key(signer.public_key()),False)
           .add_extension(x509.KeyUsage(not ca,False,False,False,False,ca,ca,False,False),True))
        if not ca:c=c.add_extension(x509.ExtendedKeyUsage([EKU.SERVER_AUTH if server else EKU.CLIENT_AUTH]),False)
        if server:c=c.add_extension(x509.SubjectAlternativeName([x509.IPAddress(ip_address(address))]),False)
        return k,c.sign(signer,hashes.SHA256())
    roots=issue('ESP CA')
    clients=issue('Clients CA')
    key,server=issue('ESP',roots,True)
    phone,cert=issue('iPhone',clients)
    def der(c):return c.public_bytes(ser.Encoding.DER)
    board=(der(server),der(clients[1]),key.private_bytes(ser.Encoding.DER,ser.PrivateFormat.TraditionalOpenSSL,ser.NoEncryption()))
    assert all(0<len(x)<=1536 for x in board)
    archive=pkcs12.serialize_key_and_certificates(b'LightHome iPhone',phone,cert,[clients[1]],ser.BestAvailableEncryption(password))
    assert pkcs12.load_key_and_certificates(archive,password)[1]==cert
    return board,archive


class Window(ct.Structure):
    _fields_ = [('deadline', ct.c_int64), ('remaining', ct.c_uint)]


class Grant(ct.Structure):
    _fields_ = [('digest', ct.c_ubyte * 32), ('data', ct.c_ubyte * 4096), ('size', ct.c_size_t)]


Commit = ct.CFUNCTYPE(ct.c_bool)
host = '127.0.0.1'
password = secrets.token_hex(32)
token = secrets.token_hex(32)
board, archive = create(host, password.encode())
other, _ = create(host, password.encode())
grant = Grant()
grant.digest[:] = hashlib.sha256(token.encode()).digest()
grant.data[:len(archive)] = archive
grant.size = len(archive)
used = False


@Commit
def mark():
    global used
    if used:
        return False
    used = True
    return True


def now():
    return time.monotonic_ns() // 1000


def window():
    return Window(now() + 120_000_000, 5)


class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def send(self, code, payload, mime='application/json'):
        self.send_response(code)
        self.send_header('Content-Type', mime)
        self.send_header('Content-Length', str(len(payload)))
        self.end_headers()
        self.wfile.write(payload)

    def do_GET(self):
        if self.server is control and self.path == '/fixture':
            fields = ['LH1', 'lighthome-123456.local', str(setup.server_port),
                      base64.b64encode(board[0]).decode(), token, password]
            wrong = fields.copy()
            wrong[3] = base64.b64encode(other[0]).decode()
            self.send(200, json.dumps(dict(label=':'.join(fields), wrong=':'.join(wrong),
                                          admin=admin.server_port)).encode())
        elif self.server is admin and self.connection.getpeercert() and self.path == '/v1/config':
            self.send(200, b'{"revision":"8","topology":{"lamps":[{"id":"desk","peer":{"type":"matter"},"profile":"rgb","endpoint":1}],"wheels":[]}}')
        else:
            self.send(404, b'')

    def do_POST(self):
        if self.server is setup and self.path == '/setup/claim' and consume(
                state, grant, self.headers.get('Authorization', '').encode(), now(), mark):
            self.send(200, archive, 'application/x-pkcs12')
        else:
            self.send(403, b'')


def server(folder, mutual=False):
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    cert, key = folder/'cert', folder/'key'
    cert.write_bytes(x509.load_der_x509_certificate(board[0]).public_bytes(ser.Encoding.PEM))
    key.write_bytes(ser.load_der_private_key(board[2], None).private_bytes(
        ser.Encoding.PEM, ser.PrivateFormat.PKCS8, ser.NoEncryption()))
    context.load_cert_chain(cert, key)
    cert.unlink()
    key.unlink()
    if mutual:
        context.load_verify_locations(cadata=board[1])
        context.verify_mode = ssl.CERT_REQUIRED
    while True:
        service = http.server.HTTPServer((host, 0), Handler)
        if service.server_port >= 49152:
            break
        service.server_close()
    service.socket = context.wrap_socket(service.socket, server_side=True)
    return service


with tempfile.TemporaryDirectory() as path:
    folder = pathlib.Path(path)
    source = pathlib.Path(__file__).resolve().parents[1]/'main'/'hub_claim.c'
    if shutil.which('pkg-config'):
        flags = subprocess.check_output(['pkg-config', '--cflags', '--libs', 'openssl'], text=True).split()
    else:
        prefix = subprocess.check_output(['brew', '--prefix', 'openssl@3'], text=True).strip()
        flags = ['-I'+prefix+'/include', '-L'+prefix+'/lib', '-lcrypto']
    subprocess.run(['cc', '-shared', '-fPIC', '-Wall', '-Werror', str(source), '-o',
                    str(folder/'claim.so'), *flags], check=True)
    consume = ct.CDLL(str(folder/'claim.so')).lh_claim_consume
    consume.argtypes = [ct.POINTER(Window), ct.POINTER(Grant), ct.c_char_p, ct.c_int64, Commit]
    consume.restype = ct.c_bool
    proof = ('Bearer ' + token).encode()
    assert not consume(Window(10, 5), grant, proof, 10, mark)
    blocked = window()
    for _ in range(5):
        assert not consume(blocked, grant, ('Bearer ' + secrets.token_hex(32)).encode(), now(), mark)
    assert not consume(blocked, grant, proof, now(), mark)
    assert not consume(window(), grant, proof, now(), Commit(lambda: False))
    assert not used
    state = window()
    admin = server(folder, True)
    setup = server(folder)
    control = http.server.HTTPServer((host, 0), Handler)
    for service in [setup, admin, control]:
        threading.Thread(target=service.serve_forever, daemon=True).start()
    print(control.server_port, flush=True)
    for _ in range(240):
        if used:
            assert not consume(state, grant, proof, now(), mark)
            assert not consume(window(), grant, proof, now(), mark)
            print('Claim accepted once. Replay denied after session reset.', flush=True)
            time.sleep(20)
            break
        time.sleep(0.5)
    assert used
