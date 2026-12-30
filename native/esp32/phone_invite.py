"""One private Mac enrollment window. Only the ephemeral QR renderer receives the bearer."""
import base64
import errno
import hmac
import os
import secrets
import socket
import ssl
import stat
import threading
import time
from datetime import datetime, timedelta, timezone
from ipaddress import IPv4Address, IPv4Network
from pathlib import Path

from cryptography import x509
from cryptography.exceptions import UnsupportedAlgorithm
from cryptography.hazmat.primitives import hashes, serialization as ser
from cryptography.hazmat.primitives.asymmetric import ec
from cryptography.x509.oid import ExtendedKeyUsageOID as EKU, NameOID, SignatureAlgorithmOID


def _name(label):
    return x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, "LightHome " + label)])


def _certificate(label, public, signer, issuer, usage, addresses=()):
    now = datetime.now(timezone.utc)
    ca = usage is None
    builder = (x509.CertificateBuilder().subject_name(_name(label)).issuer_name(issuer)
               .public_key(public).serial_number(x509.random_serial_number())
               .not_valid_before(now - timedelta(minutes=5))
               .not_valid_after(now + timedelta(days=3650 if ca else 365))
               .add_extension(x509.BasicConstraints(ca, 0 if ca else None), critical=True)
               .add_extension(x509.KeyUsage(not ca, False, False, False, False, ca, ca, False, False), True)
               .add_extension(x509.SubjectKeyIdentifier.from_public_key(public), False)
               .add_extension(x509.AuthorityKeyIdentifier.from_issuer_public_key(signer.public_key()), False))
    if usage:
        builder = builder.add_extension(x509.ExtendedKeyUsage([usage]), False)
    if addresses:
        builder = builder.add_extension(x509.SubjectAlternativeName([x509.IPAddress(a) for a in addresses]), False)
    return builder.sign(signer, hashes.SHA256())


def _check(condition):
    if not condition:
        raise ValueError("Invalid or incompatible phone enrollment material")


def _identity(path, label, create, addresses=()):
    usage = EKU.SERVER_AUTH if addresses else None
    if create:
        key = ec.generate_private_key(ec.SECP256R1())
        cert = _certificate(label, key.public_key(), key, _name(label), usage, addresses)
        with os.fdopen(os.open(path, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o600), "wb") as file:
            file.write(cert.public_bytes(ser.Encoding.PEM))
            file.write(key.private_bytes(ser.Encoding.PEM, ser.PrivateFormat.PKCS8, ser.NoEncryption()))
            file.flush()
            os.fsync(file.fileno())
    with os.fdopen(os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK), "rb") as file:
        st = os.fstat(file.fileno())
        _check(stat.S_ISREG(st.st_mode) and st.st_uid == os.getuid() and st.st_nlink == 1
               and stat.S_IMODE(st.st_mode) == 0o600 and 0 < st.st_size <= 4096)
        pem = file.read(4097)
    key = ser.load_pem_private_key(pem, None)
    cert = x509.load_pem_x509_certificate(pem)
    cert.verify_directly_issued_by(cert)
    if hasattr(cert, "not_valid_before_utc"):
        start, end = cert.not_valid_before_utc, cert.not_valid_after_utc
    else:  # Older cryptography versions expose naive UTC timestamps.
        start = cert.not_valid_before.replace(tzinfo=timezone.utc)
        end = cert.not_valid_after.replace(tzinfo=timezone.utc)
    _check(isinstance(key, ec.EllipticCurvePrivateKey) and isinstance(key.curve, ec.SECP256R1)
           and cert.public_key() == key.public_key() and cert.subject == _name(label)
           and start <= datetime.now(timezone.utc) < end)
    ext = cert.extensions.get_extension_for_class
    _check(ext(x509.BasicConstraints).value.ca == (not addresses)
           and ext(x509.KeyUsage).value.key_cert_sign == (not addresses))
    if addresses:
        _check(list(ext(x509.ExtendedKeyUsage).value) == [EKU.SERVER_AUTH]
               and ext(x509.SubjectAlternativeName).value.get_values_for_type(x509.IPAddress) == list(addresses))
    return key, cert


class Invite:
    """One instance per QR. A new invite reuses the directory's pinned identity."""

    def __init__(self, mac_ip: str, esp_ip: str, directory: Path):
        addresses = (IPv4Address(mac_ip), IPv4Address(esp_ip))
        private = tuple(map(IPv4Network, ("10.0.0.0/8", "172.16.0.0/12", "192.168.0.0/16")))
        _check(addresses[0] != addresses[1] and (
            all(any(ip in net for net in private) for ip in addresses)
            or all(ip.is_loopback for ip in addresses)))
        self._mac, self._esp = map(str, addresses)
        directory.mkdir(mode=0o700, parents=True, exist_ok=True)
        st = directory.lstat()
        _check(stat.S_ISDIR(st.st_mode) and st.st_uid == os.getuid() and stat.S_IMODE(st.st_mode) == 0o700)
        ca, server = directory / "phone-ca.pem", directory / "phone-server.pem"
        create = not (os.path.lexists(ca) or os.path.lexists(server))
        self._issuer, self._ca = _identity(ca, "Clients CA", create)
        key, leaf = _identity(server, "ESP", create, addresses)
        _check(key.public_key() != self._issuer.public_key())
        self.server_der = leaf.public_bytes(ser.Encoding.DER)
        self.ca_der = self._ca.public_bytes(ser.Encoding.DER)
        self.key_der = key.private_bytes(ser.Encoding.DER, ser.PrivateFormat.PKCS8, ser.NoEncryption())
        self._tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        self._tls.minimum_version = ssl.TLSVersion.TLSv1_2
        self._tls.load_cert_chain(str(server))
        self._thread = None
        self._stop = threading.Event()
        self._claimed = None

    def start(self) -> str:
        _check(self._thread is None and not self._stop.is_set())
        listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        try:
            for _ in range(32):
                port = 49152 + secrets.randbelow(16384)
                try:
                    listener.bind((self._mac, port))
                    break
                except OSError as err:
                    if err.errno != errno.EADDRINUSE:
                        raise
            else:
                raise OSError("No available setup port")
            listener.listen(2)
            listener.settimeout(0.2)
            token = secrets.token_hex(32)
            self._deadline = time.monotonic() + 120
            self._thread = threading.Thread(target=self._serve, args=(listener, token), daemon=True)
            self._thread.start()
        except BaseException:
            listener.close()
            raise
        pin = base64.b64encode(self.server_der).decode("ascii")
        return f"LH3:{self._mac}:{port}:{pin}:{token}:{self._esp}"

    def close(self):
        self._stop.set()
        if self._thread is not None:
            self._thread.join()

    def _active(self):
        return not self._stop.is_set() and time.monotonic() < self._deadline

    def _serve(self, listener, token):
        with listener:
            remaining = 5
            while self._active() and remaining:
                try:
                    conn, _ = listener.accept()
                except socket.timeout:
                    continue
                except OSError:
                    break
                remaining -= 1
                try:
                    with conn:
                        conn.settimeout(3)
                        with self._tls.wrap_socket(conn, server_side=True) as tls:
                            try:
                                data = self._request(tls, token)
                                response = self._claim(data)
                                status = b"200 OK"
                            except (ValueError, UnsupportedAlgorithm, x509.InvalidVersion):
                                response, status = b"", b"403 Forbidden"
                            if self._active():
                                tls.sendall(b"HTTP/1.1 " + status + b"\r\nConnection: close\r\n"
                                            b"Cache-Control: no-store\r\nContent-Type: application/pkix-cert\r\n"
                                            b"Content-Length: " + str(len(response)).encode() + b"\r\n\r\n" + response)
                except OSError:
                    pass  # Lost responses may retry only with the same signed request.

    def _request(self, tls, token):
        buf = bytearray()
        end = min(self._deadline, time.monotonic() + 4)

        def receive():
            remaining = end - time.monotonic()
            _check(remaining > 0 and self._active())
            tls.settimeout(remaining)
            block = tls.recv(2048)
            _check(block)
            buf.extend(block)

        while b"\r\n\r\n" not in buf:
            receive()
            _check(len(buf) <= 8192)
        header, _, body = bytes(buf).partition(b"\r\n\r\n")
        lines = header.split(b"\r\n")
        _check(lines[0] == b"POST /setup/claim HTTP/1.1")
        fields = {}
        for line in lines[1:]:
            name, colon, value = line.partition(b":")
            name = name.lower()
            _check(colon and name and name == name.strip() and name not in fields)
            fields[name] = value.strip()
        _check(b"transfer-encoding" not in fields and b"content-encoding" not in fields
               and fields.get(b"content-type", b"").lower() == b"application/pkcs10"
               and hmac.compare_digest(fields.get(b"authorization", b""), b"Bearer " + token.encode()))
        size = fields.get(b"content-length", b"")
        _check(size.isdigit() and len(size) <= 3 and 0 < int(size) <= 768)
        buf[:] = body
        while len(buf) < int(size):
            receive()
        _check(len(buf) == int(size))
        return bytes(buf)

    def _claim(self, data):
        _check(self._active())
        if self._claimed:
            _check(self._claimed[0] == data)
            return self._claimed[1]
        csr = x509.load_der_x509_csr(data)
        public = csr.public_key()
        _check(isinstance(public, ec.EllipticCurvePublicKey) and isinstance(public.curve, ec.SECP256R1)
               and csr.signature_algorithm_oid == SignatureAlgorithmOID.ECDSA_WITH_SHA256
               and csr.is_signature_valid and csr.public_bytes(ser.Encoding.DER) == data)
        # Discard requested extensions and subject. Only the public key is granted.
        leaf = _certificate("Phone", public, self._issuer, self._ca.subject, EKU.CLIENT_AUTH)
        cert = leaf.public_bytes(ser.Encoding.DER)
        _check(self._active() and len(cert) <= 768)
        self._claimed = (data, cert)
        return cert
