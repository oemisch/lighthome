"""Loopback only. Generate ephemeral credentials in memory, never print the label."""
import base64
import ctypes as ct
import hashlib
import http.server
import json
import pathlib
import secrets
import ssl
import os
import subprocess
import tempfile
import threading
import time

from cryptography import x509
from cryptography.x509.oid import NameOID,ExtendedKeyUsageOID as EKU
from cryptography.hazmat.primitives import hashes,serialization as ser
from cryptography.hazmat.primitives.asymmetric import ec

from ipaddress import ip_address
from datetime import datetime,timedelta,timezone
def create(address):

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

    def der(c):return c.public_bytes(ser.Encoding.DER)
    board=(der(server),der(clients[1]),key.private_bytes(ser.Encoding.DER,ser.PrivateFormat.TraditionalOpenSSL,ser.NoEncryption()))
    assert all(0<len(x)<=1536 for x in board)
    issuer = clients[0].private_bytes(ser.Encoding.DER, ser.PrivateFormat.TraditionalOpenSSL, ser.NoEncryption())
    return board, issuer


class Window(ct.Structure):
    _fields_ = [('deadline', ct.c_int64), ('remaining', ct.c_uint)]


class Grant(ct.Structure):
    _fields_ = [('digest', ct.c_ubyte * 32), ('key', ct.c_char_p), ('size', ct.c_size_t),
                ('ca', ct.c_char_p), ('ca_size', ct.c_size_t),
                ('start', ct.c_char_p), ('end', ct.c_char_p)]


class Pending(ct.Structure):
    _fields_ = [('id', ct.c_ubyte * 32), ('digest', ct.c_ubyte * 32),
                ('size', ct.c_uint32), ('leaf', ct.c_ubyte * 768)]


host = '127.0.0.1'
token = secrets.token_hex(32)
board, issuer = create(host)
other, _ = create(host)
grant = Grant()
grant.digest[:] = hashlib.sha256(token.encode()).digest()
grant.ca = board[1]
grant.ca_size = len(board[1])
grant.key = issuer
grant.size = len(issuer)
utc = datetime.now(timezone.utc)
grant.start = (utc - timedelta(minutes=5)).strftime('%Y%m%d%H%M%S').encode()
grant.end = (utc + timedelta(days=1)).strftime('%Y%m%d%H%M%S').encode()
done = threading.Event()
first = None
confirmed = False

def now():
    return time.monotonic_ns() // 1000


def window():
    return Window(now() + 120_000_000, 5)


def issue(csr, proof, state):
    record = Pending()
    if not lib.lh_claim_issue(state, grant, proof, now(), csr, len(csr), record):
        return None
    assert bytes(record.id) == hashlib.sha256(csr).digest()
    return bytes(record.leaf[:record.size])


def check_failures(csr, proof):
    assert not issue(csr, proof, Window(now(), 5))
    blocked = window()
    for _ in range(5):
        assert not issue(csr, ('Bearer ' + secrets.token_hex(32)).encode(), blocked)
    assert not issue(csr, proof, blocked)
    assert not issue(csr[:-1] + bytes([csr[-1] ^ 1]), proof, window())
    lib.lh_test_fault(1)
    assert not issue(csr, proof, window())
    lib.lh_test_fault(0)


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
            fields = ['LH2', 'lighthome-123456.local', str(setup.server_port),
                      base64.b64encode(board[0]).decode(), token]
            wrong = fields.copy()
            wrong[3] = base64.b64encode(other[0]).decode()
            self.send(200, json.dumps(dict(label=':'.join(fields), wrong=':'.join(wrong),
                                          admin=admin.server_port)).encode())
        elif self.server is admin and self.path == '/v1/config':
            peer = self.connection.getpeercert(binary_form=True)
            assert lib.lh_claim_authorized(peer, len(peer))
            done.set()
            self.send(200, b'{"revision":"8","topology":{"lamps":[{"id":"desk","peer":{"type":"matter"},"profile":"rgb","endpoint":1}],"wheels":[]}}')
        else:
            self.send(404, b'')

    def do_POST(self):
        global first, confirmed, state
        if self.server is setup and self.path == '/setup/claim':
            csr = self.rfile.read(int(self.headers['Content-Length']))
            proof = self.headers.get('Authorization', '').encode()
            if first is None:
                state = window()
                check_failures(csr, proof)
            leaf = issue(csr, proof, state)
            assert leaf
            if first is None:
                first = leaf
                # Simulate lost response and fresh volatile firmware state.
                state = window()
                rival = x509.CertificateSigningRequestBuilder().subject_name(
                    x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, 'Rival')])).sign(
                        ec.generate_private_key(ec.SECP256R1()), hashes.SHA256()).public_bytes(ser.Encoding.DER)
                assert not issue(rival, proof, state)
                assert not lib.lh_claim_authorized(first, len(first))
                print('pending persisted, rival denied, first reply lost', flush=True)
                self.send(503, b'')
                return
            assert leaf == first
            self.send(200, leaf, 'application/pkix-cert')
        elif self.server is admin and self.path == '/setup/confirm':
            peer = self.connection.getpeercert(binary_form=True)
            assert peer == first
            if not confirmed:
                assert not lib.lh_claim_confirm(other[0], len(other[0]), now(), state.deadline)
                assert not lib.lh_claim_confirm(peer, len(peer), now(), 0)
                lib.lh_test_fault(1)
                assert not lib.lh_claim_confirm(peer, len(peer), now(), state.deadline)
                assert not lib.lh_claim_authorized(peer, len(peer))
                lib.lh_test_fault(0)
            assert lib.lh_claim_confirm(peer, len(peer), now(), state.deadline)
            if not confirmed:
                confirmed = True
                state = window()
                print('mTLS confirmed, final reply lost', flush=True)
                self.send(503, b'')
                return
            print('same phone resumed, confirmation idempotent', flush=True)
            self.send(204, b'')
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
    mb = source.parents[3]/'target/esp32-toolchain/esp-idf/components/mbedtls/mbedtls'
    libs = pathlib.Path(os.environ['LH_MBED_BUILD'])/'library'
    subprocess.run(['cc', '-shared', '-fPIC', '-Wall', '-Werror', '-I'+str(mb/'include'),
                    '-I'+str(pathlib.Path(__file__).parent), str(source),
                    str(libs/'libmbedx509.a'), str(libs/'libmbedcrypto.a'),
                    '-o', str(folder/'claim.so')], check=True)
    lib = ct.CDLL(str(folder/'claim.so'))
    lib.lh_claim_issue.argtypes = [ct.POINTER(Window), ct.POINTER(Grant), ct.c_char_p, ct.c_int64,
                                   ct.c_char_p, ct.c_size_t, ct.POINTER(Pending)]
    lib.lh_claim_issue.restype = ct.c_bool
    lib.lh_claim_authorized.argtypes = [ct.c_char_p, ct.c_size_t]
    lib.lh_claim_authorized.restype = ct.c_bool
    lib.lh_claim_confirm.argtypes = [ct.c_char_p, ct.c_size_t, ct.c_int64, ct.c_int64]
    lib.lh_claim_confirm.restype = ct.c_bool
    state = window()
    admin = server(folder, True)
    setup = server(folder)
    control = http.server.HTTPServer((host, 0), Handler)
    for service in [setup, admin, control]:
        threading.Thread(target=service.serve_forever, daemon=True).start()
    print(control.server_port, flush=True)
    assert done.wait(480)
    time.sleep(5)
