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
import select
import signal
import sys
import socket
from cryptography.fernet import Fernet
import time

from cryptography import x509
from cryptography.x509.oid import NameOID,ExtendedKeyUsageOID as EKU
from cryptography.hazmat.primitives import hashes,serialization as ser
from cryptography.hazmat.primitives.asymmetric import ec

from ipaddress import ip_address
from datetime import datetime,timedelta,timezone
def create(address, expired=False):

    def issue(name,issuer=None,server=False):
        k=ec.generate_private_key(ec.SECP256R1())
        subject=x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, 'LightHome '+name)])
        now=datetime.now(timezone.utc) - timedelta(days=60 if expired else 0)
        ca=issuer is None
        signer,parent=(k,subject) if ca else (issuer[0],issuer[1].subject)
        c=(x509.CertificateBuilder().subject_name(subject).issuer_name(parent).public_key(k.public_key())
           .serial_number(x509.random_serial_number()).not_valid_before(now-timedelta(minutes=5)).not_valid_after(now+timedelta(days=30))
           .add_extension(x509.BasicConstraints(ca=ca,path_length=0 if ca else None),True)
           .add_extension(x509.SubjectKeyIdentifier.from_public_key(k.public_key()),False)
           .add_extension(x509.AuthorityKeyIdentifier.from_issuer_public_key(signer.public_key()),False)
           .add_extension(x509.KeyUsage(not ca,False,False,False,False,ca,ca,False,False),True))
        if not ca:c=c.add_extension(x509.ExtendedKeyUsage([EKU.SERVER_AUTH if server else EKU.CLIENT_AUTH]),False)
        if server:c=c.add_extension(x509.SubjectAlternativeName([x509.IPAddress(ip_address(address)), x509.DNSName("lighthome-123456.local")]),False)
        return k,c.sign(signer,hashes.SHA256())
    roots=issue('ESP CA')
    clients=issue('Clients CA')
    key,server=issue('ESP',roots,True)

    def der(c):return c.public_bytes(ser.Encoding.DER)
    board=(der(server),der(clients[1]),key.private_bytes(ser.Encoding.DER,ser.PrivateFormat.TraditionalOpenSSL,ser.NoEncryption()))
    assert all(0<len(x)<=1536 for x in board)
    issuer = clients[0].private_bytes(ser.Encoding.DER, ser.PrivateFormat.TraditionalOpenSSL, ser.NoEncryption())
    return board, issuer, der(roots[1])


class Window(ct.Structure):
    _fields_ = [('deadline', ct.c_int64), ('remaining', ct.c_uint)]


class Grant(ct.Structure):
    _fields_ = [('digest', ct.c_ubyte * 32), ('key', ct.c_char_p), ('size', ct.c_size_t),
                ('ca', ct.c_char_p), ('ca_size', ct.c_size_t),
                ('start', ct.c_char_p), ('end', ct.c_char_p)]


class Pending(ct.Structure):
    _fields_ = [('id', ct.c_ubyte * 32), ('digest', ct.c_ubyte * 32),
                ('size', ct.c_uint32), ('leaf', ct.c_ubyte * 768)]


class Clock(ct.Structure):
    _fields_ = [('key', ct.c_ubyte * 32), ('ip', ct.c_char * 16), ('port', ct.c_uint16)]


class Der(ct.Structure):
    _fields_ = [('data', ct.c_ubyte * 1536), ('size', ct.c_uint32)]


class Profile(ct.Structure):
    _fields_ = [('server', Der), ('key', Der), ('clients', Der), ('clock', Clock)]


power = os.getenv('LH_TEST_POWER') == '1'
renew = os.getenv('LH_TEST_RENEW') == '1'
host = '127.0.0.1'
token = secrets.token_hex(32)
board, issuer, server_root = create(host)
other, _, _ = create(host)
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
    return Window(min(now() + 120_000_000, deadline), 5)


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
        if self.server is not control:
            done.set()

    def do_GET(self):
        if self.server is control and self.path == '/fixture':
            fields = ['LH2', 'lighthome-123456.local', str(setup.server_port),
                      base64.b64encode(board[0]).decode(), token]
            wrong = fields.copy()
            wrong[3] = base64.b64encode(other[0]).decode()
            self.send(200, json.dumps(dict(label=':'.join(fields), wrong=':'.join(wrong),
                                          admin=admin.server_port, renewal=renew, power=power, root=b64(server_root))).encode())
        elif self.server is admin and self.path == '/v1/config':
            peer = self.connection.getpeercert(binary_form=True)
            assert lib.lh_claim_authorized(peer, len(peer))
            assert not lib.lh_claim_authorized(other[0], len(other[0]))
            if power:
                lamp = dict(id='desk', peer=dict(type='zigbee', ieee='1122334455667788'),
                            profile='rgb', endpoint=1, enabled=True, appleHome=True, bridgeEndpoint=2)
                config = dict(revision='8', topology=dict(lamps=[lamp], wheels=[]))
                target = ct.create_string_buffer(41)
                if lib.lh_power_scope(8, hashlib.sha256(peer).digest(), target):
                    config['powerTargets'] = [target.value.decode()]
                self.send(200, json.dumps(config).encode())
                return
            self.send(200, b'{"revision":"8","topology":{"lamps":[{"id":"desk","peer":{"type":"matter"},"profile":"rgb","endpoint":1}],"wheels":[]}}')
        else:
            self.send(404, b'')

    def rotation(self):
        peer = self.connection.getpeercert(binary_form=True)
        boot = json.loads(vault.decrypt((folder/'nvs').read_bytes()))
        candidate = Pending.from_buffer_copy(base64.b64decode(boot['candidate'])) if boot.get('candidate') else Pending()
        if self.path == '/lab/offer':
            csr = self.rfile.read(int(self.headers['Content-Length']))
            signer = vault.decrypt((folder/'test-issuer').read_bytes())
            grant.key, grant.size = signer, len(signer)
            grant.end = (utc + timedelta(days=14)).strftime('%Y%m%d%H%M%S').encode()
            assert not lib.lab_offer(grant, peer, len(peer), csr[:-1], len(csr)-1, candidate)
            assert lib.lab_offer(grant, peer, len(peer), csr, len(csr), candidate)
            if not boot.get('candidate'):
                boot.update(candidate=b64(bytes(candidate)), issued=sample)
                save(boot)
                print('offer durable, response lost', flush=True)
                self.send(503, b'')
                return
            assert sample < boot['issued'] + 600
            self.send(200, bytes(candidate.leaf[:candidate.size]), 'application/pkix-cert')
            return
        issued = boot.get('issued', 0)
        def commit(at):
            return lib.lab_commit(grant, peer, len(peer), candidate, at, issued)
        if candidate.size:
            assert not commit(issued-1) and not commit(issued+600)
            lib.lh_test_fault(1)
            assert not commit(sample) and lib.lh_claim_authorized(first, len(first))
            lib.lh_test_fault(0)
            assert not lib.lh_claim_authorized(peer, len(peer))
            assert commit(sample) and not lib.lh_claim_authorized(first, len(first))
            record = Pending()
            lib.lh_test_snapshot(record)
            boot.update(pending=b64(bytes(record)), candidate='', retired=b64(first))
            save(boot)
            print('renewed owner durable, confirmation lost', flush=True)
            self.send(503, b'')
        else:
            assert boot.get('retired') and commit(sample)
            self.send(204, b'')

    def do_POST(self):
        global first, confirmed, state
        if power and self.server is admin and self.path == '/v1/power':
            peer = self.connection.getpeercert(binary_form=True)
            if not lib.lh_claim_authorized(peer, len(peer)):
                return self.send(403, b'{}')
            size = int(self.headers.get('Content-Length', '0'))
            if not 5 <= size <= 63 or self.headers.get('Content-Type') != 'text/plain':
                return self.send(400, b'{}')
            receipt = ct.create_string_buffer(144)
            result = lib.lh_power_execute(8, hashlib.sha256(peer).digest(), self.rfile.read(size), size, receipt)
            if result == 0:
                print('stale action denied after scope revocation', flush=True)
                return self.send(409, b'{"error":"scope_changed"}')
            assert result == 1
            return self.send(202, receipt.value)
        if renew and self.server is admin and self.path in ('/lab/offer', '/lab/commit'):
            self.rotation()
            return
        if self.server is setup and self.path == '/setup/claim':
            csr = self.rfile.read(int(self.headers['Content-Length']))
            proof = self.headers.get('Authorization', '').encode()
            if first is None:
                state = window()
                check_failures(csr, proof)
            leaf = issue(csr, proof, state)
            assert leaf
            assert x509.load_der_x509_certificate(leaf).extensions.get_extension_for_class(x509.ExtendedKeyUsage).value == x509.ExtendedKeyUsage([EKU.CLIENT_AUTH])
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
                persist()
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
            assert lib.lh_claim_confirm(peer, len(peer), now(), state.deadline if not confirmed else 0)
            if not confirmed:
                confirmed = True
                state = window()
                print('mTLS confirmed, final reply lost', flush=True)
                persist()
                self.send(503, b'')
                return
            print('same phone resumed, confirmation idempotent', flush=True)
            self.send(204, b'')
        else:
            self.send(403, b'')


def persist():
    record = Pending()
    lib.lh_test_snapshot(record)
    save(dict(board=[b64(x) for x in board], issuer=b64(issuer) if not confirmed else '',
              digest=b64(bytes(grant.digest)), owner=confirmed, pending=b64(bytes(record)),
              clock=b64(clock_key), floor=sample, deadline=deadline))


def b64(data):
    return base64.b64encode(data).decode()


def save(data):
    tmp = folder/'staging'
    with tmp.open('wb') as f:
        f.write(vault.encrypt(json.dumps(data).encode()))
        f.flush()
        os.fsync(f.fileno())
    tmp.replace(folder/'nvs')


def read_clock(boot, wrong=False):
    key = secrets.token_bytes(32) if wrong else base64.b64decode(boot['clock'])
    source = Clock()
    source.key[:] = key
    source.ip = host.encode()
    source.port = clock_port
    value = ct.c_uint64()
    assert not lib.lh_clock_read(source, 4102444799, ct.byref(value))
    if not lib.lh_clock_read(source, boot['floor'], ct.byref(value)):
        return None
    assert lib.lh_clock_current(value.value, 0, value.value)
    assert not lib.lh_clock_current(value.value, 1200000000, value.value+1200)
    assert not lib.lh_clock_current(value.value, 1000000, value.value-30)
    return value.value


def bind(fd, mutual):
    service = http.server.HTTPServer((host, 0), Handler, bind_and_activate=False)
    service.socket.close()
    service.socket = socket.socket(fileno=fd)
    service.server_port = service.socket.getsockname()[1]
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
    service.socket = context.wrap_socket(service.socket, server_side=True)
    return service


def listener():
    while True:
        service = http.server.HTTPServer((host, 0), Handler)
        if service.server_port >= 49152:
            return service
        service.server_close()


def load_library():
    global lib
    lib = ct.CDLL(str(folder/'claim.so'))
    lib.lh_clock_read.argtypes = [ct.POINTER(Clock), ct.c_uint64, ct.POINTER(ct.c_uint64)]
    lib.lh_clock_read.restype = ct.c_bool
    lib.lh_clock_current.argtypes = [ct.c_uint64, ct.c_int64, ct.c_uint64]
    lib.lh_clock_current.restype = ct.c_bool
    lib.lh_boot_valid.argtypes = [ct.POINTER(Profile), ct.c_char_p, ct.c_size_t]
    lib.lh_boot_valid.restype = ct.c_bool
    lib.lh_test_reload.argtypes = [ct.POINTER(Pending), ct.c_bool]
    lib.lh_test_snapshot.argtypes = [ct.POINTER(Pending)]
    lib.lh_claim_issue.argtypes = [ct.POINTER(Window), ct.POINTER(Grant), ct.c_char_p, ct.c_int64,
                                   ct.c_char_p, ct.c_size_t, ct.POINTER(Pending)]
    lib.lh_claim_issue.restype = ct.c_bool
    lib.lh_claim_authorized.argtypes = [ct.c_char_p, ct.c_size_t]
    lib.lh_claim_authorized.restype = ct.c_bool
    lib.lh_claim_confirm.argtypes = [ct.c_char_p, ct.c_size_t, ct.c_int64, ct.c_int64]
    lib.lh_claim_confirm.restype = ct.c_bool
    if power:
        scope = [ct.c_uint64, ct.c_char_p, ct.c_char_p]
        lib.lh_power_authorize.argtypes = lib.lh_power_scope.argtypes = scope
        lib.lh_power_scope.restype = lib.lh_power_authorize.restype = ct.c_bool
        lib.lh_power_execute.argtypes = scope + [ct.c_size_t, ct.c_char_p]
        lib.lh_power_grant_load.argtypes = lib.lh_power_grant_save.argtypes = [ct.c_char_p, ct.c_size_t]
        lib.lh_power_grant_save.restype = lib.lh_power_revoke.restype = ct.c_bool
    if renew:
        base = [ct.POINTER(Grant), ct.c_char_p, ct.c_size_t]
        lib.lab_offer.argtypes = base + [ct.c_char_p, ct.c_size_t, ct.POINTER(Pending)]
        lib.lab_commit.argtypes = base + [ct.POINTER(Pending), ct.c_uint64, ct.c_uint64]


def worker():
    global board, issuer, confirmed, state, first, control, admin, setup, sample, clock_key, deadline
    load_library()
    boot = json.loads(vault.decrypt((folder/'nvs').read_bytes()))
    assert read_clock(boot, wrong=True) is None
    sample = read_clock(boot)
    assert sample is not None and abs(sample-time.time()) < 6
    boot['floor'] = sample
    save(boot)
    board = [base64.b64decode(x) for x in boot['board']]
    issuer = base64.b64decode(boot['issuer'])
    grant.key, grant.size = issuer, len(issuer)
    grant.ca, grant.ca_size = board[1], len(board[1])
    grant.digest[:] = base64.b64decode(boot['digest'])
    clock_key = base64.b64decode(boot['clock'])
    deadline = boot['deadline']
    state = window()
    confirmed = boot['owner']
    if power and boot.get('power_record'):
        saved = base64.b64decode(boot['power_record'])
        assert lib.lh_power_grant_save(saved, len(saved))
    control = None
    if boot['pending']:
        record = Pending.from_buffer_copy(base64.b64decode(boot['pending']))
        first = bytes(record.leaf[:record.size])
        lib.lh_test_reload(record, confirmed)
        assert lib.lh_claim_authorized(first, len(first)) == confirmed
        if boot.get('retired'):
            retired = base64.b64decode(boot['retired'])
            assert not lib.lh_claim_authorized(retired, len(retired))
            assert not lib.lab_commit(grant, retired, len(retired), Pending(), sample, 0)
        profile = Profile()
        for der, value in zip([profile.server, profile.clients, profile.key], board):
            der.data[:len(value)] = value
            der.size = len(value)
        assert lib.lh_boot_valid(profile, first, len(first))
        profile.key.data[0] ^= 1
        assert not lib.lh_boot_valid(profile, first, len(first))
        expired, _, _ = create(host, expired=True)
        for der, value in [(profile.server, expired[0]), (profile.key, expired[2])]:
            der.data[:len(value)] = value
            der.size = len(value)
        assert not lib.lh_boot_valid(profile, first, len(first))
        if boot.get('revoked'):
            lib.lh_test_revoke()
            assert not lib.lh_claim_authorized(first, len(first))
            assert not lib.lh_claim_confirm(first, len(first), now(), state.deadline)
            print('revoked owner denied on fresh boot', flush=True)
            return
    print('fresh process', os.getpid(), 'committed', confirmed, flush=True)
    admin = bind(int(sys.argv[3]), True)
    services = [admin]
    setup = None
    if not confirmed:
        setup = bind(int(sys.argv[4]), False)
        services.append(setup)
    else:
        assert not issuer
    for service in services:
        service.handle_error = lambda *_: sys.exit(2)
    while not done.is_set():
        ready, _, _ = select.select(services, [], [], 120)
        if not ready:
            raise RuntimeError('No completed simulator request')
        ready[0].handle_request()
    for service in services:
        service.server_close()


if __name__ == '__main__' and len(sys.argv) > 1:
    folder = pathlib.Path(sys.argv[1])
    clock_port = int(sys.argv[2])
    vault = Fernet(sys.stdin.buffer.read())
    worker()
elif __name__ == '__main__':
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(1))
    with tempfile.TemporaryDirectory() as path:
        folder = pathlib.Path(path)
        source = pathlib.Path(__file__).resolve().parents[1]/'main'/'hub_claim.c'
        lab = source.parents[1]/'lab'
        sources = [str(lab/'renew_fixture.c'), str(lab/'renewal.c')] if renew else [str(source)]
        if power:
            sources += [str(lab/'power_fixture.c'), str(source.with_name('power_route.c')),
                        str(source.with_name('phone_power.c'))]
        mb = source.parents[3]/'target/esp32-toolchain/esp-idf/components/mbedtls/mbedtls'
        libs = pathlib.Path(os.environ['LH_MBED_BUILD'])/'library'
        subprocess.run(['cc', '-shared', '-fPIC', '-Wall', '-Werror', '-I'+str(mb/'include'),
                        '-I'+str(pathlib.Path(__file__).parent), *sources,
                        str(source.with_name('hub_boot.c')), str(source.with_name('hub_clock.c')),
                        str(libs/'libmbedtls.a'), str(libs/'libmbedx509.a'), str(libs/'libmbedcrypto.a'),
                        '-o', str(folder/'claim.so')], check=True)
        secret = Fernet.generate_key()
        vault = Fernet(secret)
        clock_key = secrets.token_bytes(32)
        clock = subprocess.Popen(['node', str(pathlib.Path(__file__).with_name('hub_time.mjs'))],
                                 stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        try:
            clock.stdin.write(clock_key)
            clock.stdin.close()
            clock_port = int(clock.stdout.readline())
            admin, setup, control = listener(), listener(), listener()
            print(control.server_port, flush=True)
            control.timeout = 480
            control.handle_request()
            control.server_close()
            save(dict(board=[b64(x) for x in board], issuer=b64(issuer),
                      digest=b64(bytes(grant.digest)), owner=False, pending='',
                      clock=b64(clock_key), floor=int(time.time())-10, deadline=now()+120000000))
            if renew:
                # A separate synthetic issuer, never part of the controller record.
                (folder/'test-issuer').write_bytes(vault.encrypt(issuer))
            for step in range(6 + 7 * renew + 3 * power):
                # Synthetic owner grants only after the first read, revokes
                # before the third POST. The phone never sets its own scope.
                if power and step in (5, 8):
                    record = json.loads(vault.decrypt((folder/'nvs').read_bytes()))
                    load_library()
                    if step == 5:
                        owner = Pending.from_buffer_copy(base64.b64decode(record['pending']))
                        digest = hashlib.sha256(bytes(owner.leaf[:owner.size])).digest()
                        assert record['owner'] and lib.lh_power_authorize(8, digest, b'desk')
                    else:
                        assert lib.lh_power_revoke()
                    blob = ct.create_string_buffer(128)
                    size = lib.lh_power_grant_load(blob, len(blob))
                    assert size > 0 if step == 5 else size == 0
                    record['power_record'] = b64(blob.raw[:size])
                    save(record)
                if step == 5 and os.getenv('LH_TEST_ROAM') == '1':
                    class IPv6Server(http.server.HTTPServer):
                        address_family = socket.AF_INET6
                    address = ('::1', admin.server_port)
                    admin.server_close()
                    admin = IPv6Server(address, Handler)
                fds = (admin.fileno(), setup.fileno()) if step < 3 else (admin.fileno(),)
                args = [sys.executable, __file__, str(folder), str(clock_port), *map(str, fds)]
                subprocess.run(args, input=secret, pass_fds=fds, check=True, timeout=145)
                if step == 2:
                    setup.server_close()
            admin.server_close()
            final = json.loads(vault.decrypt((folder/'nvs').read_bytes()))
            assert final['owner'] and not final['issuer']
            if renew:
                assert final['retired'] and not final['candidate']
                print('PASS: renewed phone authenticated after restart, old leaf rejected', flush=True)
            final['revoked'] = True
            save(final)
            subprocess.run([sys.executable, __file__, str(folder), str(clock_port)],
                           input=secret, check=True, timeout=30)
            print('PASS: authenticated reads and revocation', flush=True)
        finally:
            clock.terminate()
            assert clock.wait(timeout=5) == 0
