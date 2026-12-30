"""Loopback only. Creates synthetic keys in a private temporary directory."""
import base64
import json
import shutil
import subprocess
import re
import socket
import ssl
import stat
import sys
import tempfile
import time
import unittest
from pathlib import Path

from cryptography import x509
from cryptography.hazmat.primitives import hashes, serialization as ser
from cryptography.hazmat.primitives.asymmetric import ec
from cryptography.x509.oid import ExtendedKeyUsageOID as EKU, NameOID

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from phone_invite import Invite


def request(curve=ec.SECP256R1(), digest=hashes.SHA256()):
    key = ec.generate_private_key(curve)
    csr = (x509.CertificateSigningRequestBuilder()
           .subject_name(x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, "Ignored")]))
           .add_extension(x509.BasicConstraints(ca=True, path_length=None), True)
           .sign(key, digest))
    return key.public_key(), csr.public_bytes(ser.Encoding.DER)


class InviteTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.directory = Path(tmp.name) / "private"
        self.mac = "127.0.0.1"
        self.esp = "127.0.0.2"
        self.invite = self.launch()
        self.addCleanup(self.invite.close)
        version, host, port, pin, self.token, target = self.invite.start().split(":")
        self.assertEqual((version,host,target), ("LH3",self.mac,self.esp))
        self.port = int(port)
        self.assertTrue(49152 <= self.port <= 65535)
        self.assertTrue(re.fullmatch("[0-9a-f]{64}",self.token) is not None)
        self.assertTrue(base64.b64decode(pin, validate=True) == self.invite.server_der)

    def launch(self):
        return Invite(self.mac,self.esp,self.directory)

    def post(self, data, token=None, mime="application/pkcs10"):
        # Apple's system Python uses LibreSSL 2.8, which cannot trust an
        # explicit non-CA leaf pin. Use a standard OpenSSL Python client
        # for the loopback exchange. Both pin and bearer stay on the pipe.
        python = sys.executable
        if ssl.OPENSSL_VERSION.startswith("LibreSSL"):
            python = shutil.which("python3.12")
            self.assertTrue(python, "Install an OpenSSL Python 3.12 for the TLS client test")
        client = """
import http.client, ssl, json, sys
host, port, pin, token, mime, body = json.load(sys.stdin)
ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
ctx.load_verify_locations(cadata=bytes.fromhex(pin))
conn = http.client.HTTPSConnection(host, port, timeout=3, context=ctx)
conn.connect()
assert conn.sock.getpeercert(binary_form=True) == bytes.fromhex(pin)
conn.request("POST", "/setup/claim", bytes.fromhex(body),
             {"Content-Type": mime, "Authorization": "Bearer " + token})
reply = conn.getresponse()
data = reply.read()
assert len(data) == int(reply.getheader("Content-Length"))
assert reply.status != 200 or reply.getheader("Content-Type") == "application/pkix-cert"
json.dump([reply.status, data.hex()], sys.stdout)
conn.close()
"""
        payload = [self.mac,self.port,self.invite.server_der.hex(),token or self.token,mime,data.hex()]
        result = subprocess.run([python,"-I","-c",client],input=json.dumps(payload),
                                text=True,stdout=subprocess.PIPE,timeout=6,check=True)
        status,body = json.loads(result.stdout)
        return status,bytes.fromhex(body)

    def test_persistence(self):
        self.assertEqual(stat.S_IMODE(self.directory.stat().st_mode),0o700)
        for file in self.directory.iterdir():
            self.assertEqual(stat.S_IMODE(file.stat().st_mode),0o600)
            self.assertFalse(self.token.encode() in file.read_bytes())
        again = self.launch()
        self.addCleanup(again.close)
        self.assertTrue(self.invite.key_der == again.key_der)
        self.assertEqual(self.invite.server_der,again.server_der)
        self.assertEqual(self.invite.ca_der,again.ca_der)
        self.assertFalse(self.token == again.start().split(":")[4])
        cert = x509.load_der_x509_certificate(again.server_der)
        self.assertEqual(cert.public_key(),ser.load_der_private_key(again.key_der,None).public_key())
        ext = cert.extensions.get_extension_for_class
        self.assertEqual(list(ext(x509.ExtendedKeyUsage).value),[EKU.SERVER_AUTH])
        self.assertFalse(ext(x509.BasicConstraints).value.ca)
        self.assertEqual([str(a.value) for a in ext(x509.SubjectAlternativeName).value],[self.mac,self.esp])
        with self.assertRaises(ValueError):
            Invite(self.mac,"127.0.0.3",self.directory)

    def test_unsafe_permissions_and_partial_identity(self):
        path = self.directory / "phone-ca.pem"
        path.chmod(0o644)
        with self.assertRaises(ValueError):
            self.launch()
        path.unlink()
        with self.assertRaises(FileNotFoundError):
            self.launch()
        self.assertFalse(path.exists())

    def test_exact_retry_and_fixed_policy(self):
        public, csr = request()
        status, der = self.post(csr)
        self.assertEqual(status,200)
        self.assertTrue(0 < len(der) <= 768)
        cert = x509.load_der_x509_certificate(der)
        ca = x509.load_der_x509_certificate(self.invite.ca_der)
        cert.verify_directly_issued_by(ca)
        self.assertTrue(ca.extensions.get_extension_for_class(x509.KeyUsage).value.key_cert_sign)
        self.assertEqual(public,cert.public_key())
        self.assertEqual(cert.subject.rfc4514_string(),"CN=LightHome Phone")
        ext = cert.extensions.get_extension_for_class
        self.assertFalse(ext(x509.BasicConstraints).value.ca)
        self.assertEqual(list(ext(x509.ExtendedKeyUsage).value),[EKU.CLIENT_AUTH])
        self.assertEqual(self.post(csr),(200,der))
        self.assertEqual(self.post(request()[1]),(403,b""))
        self.assertEqual(self.post(csr,token="unrelated"),(403,b""))
        self.assertEqual(self.post(csr),(200,der))
        self.invite._thread.join(2)
        self.assertFalse(self.invite._thread.is_alive())

    def test_invalid_claims_exhaust_window(self):
        _, csr = request()
        invalid = [csr[:-1] + bytes([csr[-1]^1]),csr + b"\x00",request(ec.SECP384R1())[1],
                   request(digest=hashes.SHA384())[1]]
        for data in invalid:
            self.assertEqual(self.post(data),(403,b""))
        self.assertEqual(self.post(csr,mime="application/octet-stream"),(403,b""))
        self.invite._thread.join(2)
        self.assertFalse(self.invite._thread.is_alive())
        self.assertIsNone(self.invite._claimed)

    def test_expiry(self):
        self.invite._deadline = time.monotonic() - 1
        self.invite._thread.join(2)
        self.assertFalse(self.invite._thread.is_alive())
        with self.assertRaises(OSError):
            socket.create_connection((self.mac,self.port),timeout=1)
        with self.assertRaises(ValueError):
            self.invite.start()


if __name__ == "__main__":
    unittest.main()
