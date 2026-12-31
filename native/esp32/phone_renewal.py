"""Offline policy checks for already trusted public phone certificates. No installation API."""
from dataclasses import dataclass
from datetime import datetime, timedelta, timezone

from cryptography import x509
from cryptography.exceptions import InvalidSignature, UnsupportedAlgorithm
from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric import ec
from cryptography.x509.oid import ExtendedKeyUsageOID as EKU, SignatureAlgorithmOID


@dataclass(frozen=True)
class Schedule:
    remind_at: datetime
    expires_at: datetime
    status: str


def _window(cert):
    if hasattr(cert, "not_valid_before_utc"):
        return cert.not_valid_before_utc, cert.not_valid_after_utc
    return (cert.not_valid_before.replace(tzinfo=timezone.utc),
            cert.not_valid_after.replace(tzinfo=timezone.utc))


def schedule(server, client, ca, now: datetime) -> Schedule:
    """Schedule against the first expiry. Caller supplies trusted timezone-aware time."""
    if now.utcoffset() is None:
        raise ValueError("Expected timezone-aware time")
    starts, ends = zip(*map(_window, (server, client, ca)))
    expiry = min(ends)
    reminder = expiry - timedelta(days=30)
    if now < max(starts) or now >= expiry:
        status = "blocked"
    elif now >= reminder:
        status = "due"
    else:
        status = "current"
    return Schedule(reminder, expiry, status)


def eligible(current, candidate, now: datetime, *, client_ca=None) -> bool:
    """Check a same-key leaf replacement against an existing pin or trusted client CA."""
    if now.utcoffset() is None:
        return False
    server = client_ca is None
    try:
        start, end = _window(current)
        new_start, new_end = _window(candidate)
        key = current.public_key()
        if not (isinstance(key, ec.EllipticCurvePublicKey) and isinstance(key.curve, ec.SECP256R1)
                and start <= new_start <= now < end < new_end
                and new_end - new_start <= timedelta(days=365, minutes=5)
                and candidate.serial_number != current.serial_number
                and candidate.public_key() == key
                and candidate.subject == current.subject
                and list(candidate.extensions) == list(current.extensions)
                and len(candidate.public_bytes(serialization.Encoding.DER)) <= (1536 if server else 768)):
            return False
        ext = current.extensions.get_extension_for_class
        if (ext(x509.BasicConstraints).value.ca or ext(x509.KeyUsage).value.key_cert_sign
                or list(ext(x509.ExtendedKeyUsage).value) != [EKU.SERVER_AUTH if server else EKU.CLIENT_AUTH]):
            return False
        if server:
            # Retain both addresses and the self-signed server profile.
            if len(ext(x509.SubjectAlternativeName).value.get_values_for_type(x509.IPAddress)) != 2:
                return False
            issuer = current
        else:
            ca_start, ca_end = _window(client_ca)
            ca_ext = client_ca.extensions.get_extension_for_class
            if not (ca_start <= now < new_end <= ca_end and ca_ext(x509.BasicConstraints).value.ca
                    and ca_ext(x509.KeyUsage).value.key_cert_sign):
                return False
            issuer = client_ca
        for leaf in (current, candidate):
            if leaf.signature_algorithm_oid != SignatureAlgorithmOID.ECDSA_WITH_SHA256:
                return False
            leaf.verify_directly_issued_by(issuer)
        return True
    except (InvalidSignature, UnsupportedAlgorithm, ValueError, TypeError, x509.ExtensionNotFound):
        return False
