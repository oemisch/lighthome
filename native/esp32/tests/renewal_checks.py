"""Negative vectors for the isolated C validator. No sockets or disk keys."""
import ctypes as ct
from datetime import datetime, timedelta, timezone

from cryptography import x509
from cryptography.hazmat.primitives import hashes, serialization as ser
from cryptography.hazmat.primitives.asymmetric import ec
from cryptography.x509.oid import ExtendedKeyUsageOID as EKU, NameOID


def check(library, issuer, ca):
    validate = ct.CDLL(str(library)).lh_renew_validate
    validate.argtypes = [ct.c_char_p, ct.c_size_t] * 3
    signer = ser.load_der_private_key(issuer, None)
    parent = x509.load_der_x509_certificate(ca)
    phone, rival = [ec.generate_private_key(ec.SECP256R1()) for _ in range(2)]
    now = datetime.now(timezone.utc)

    def issue(start, end, key=phone, role=EKU.CLIENT_AUTH, name='Owner', authority=signer):
        return (x509.CertificateBuilder().issuer_name(parent.subject)
                .subject_name(x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, name)]))
                .public_key(key.public_key()).serial_number(x509.random_serial_number())
                .not_valid_before(now + timedelta(days=start)).not_valid_after(now + timedelta(days=end))
                .add_extension(x509.BasicConstraints(False, None), True)
                .add_extension(x509.KeyUsage(True, False, False, False, False, False, False, False, False), True)
                .add_extension(x509.ExtendedKeyUsage([role]), False)
                .sign(authority, hashes.SHA256()).public_bytes(ser.Encoding.DER))

    def eligible(old, new):
        return validate(old, len(old), new, len(new), ca, len(ca))

    original, candidate = issue(-10, 1), issue(-1, 14)
    assert eligible(original, candidate)
    for invalid in [original, issue(-1, 14, key=rival), issue(-1, 14, authority=rival),
                    issue(-1, 14, role=EKU.SERVER_AUTH), issue(-1, 14, name='Guest'),
                    issue(1, 14), issue(-2, -1), issue(-1, 31), candidate + b'X']:
        assert not eligible(original, invalid)
    assert not eligible(issue(-10, -1), candidate)
    assert not eligible(candidate, original)
    print('PASS: C renewal policy, positive and 11 negative cases', flush=True)


if __name__ == '__main__':
    import os
    from pathlib import Path
    import subprocess
    import tempfile
    from hub_fixture import create

    root = Path(__file__).resolve().parents[3]
    libs = Path(os.environ['LH_MBED_BUILD'])/'library'
    include = root/'target/esp32-toolchain/esp-idf/components/mbedtls/mbedtls/include'
    with tempfile.TemporaryDirectory() as work:
        library = Path(work)/'renewal.so'
        subprocess.run(['cc', '-shared', '-fPIC', '-Wall', '-Werror', '-I'+str(include),
                        str(root/'native/esp32/lab/renewal.c'), str(libs/'libmbedx509.a'),
                        str(libs/'libmbedcrypto.a'), '-o', str(library)], check=True)
        board, issuer, _ = create('127.0.0.1')
        check(library, issuer, board[1])
