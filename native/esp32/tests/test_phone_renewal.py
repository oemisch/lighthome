"""Synthetic certificates only. No filesystem identities or sockets."""
from datetime import datetime, timedelta, timezone
from ipaddress import IPv4Address
from pathlib import Path
import sys
import unittest
from unittest.mock import patch

from cryptography.hazmat.primitives.asymmetric import ec
from cryptography.x509.oid import ExtendedKeyUsageOID as EKU

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from phone_invite import _certificate, _name
from phone_renewal import eligible, schedule


class RenewalTest(unittest.TestCase):
    def setUp(self):
        self.created = datetime(2030, 1, 1, tzinfo=timezone.utc)
        self.now = self.created + timedelta(days=340)
        self.addresses = (IPv4Address("192.0.2.1"), IPv4Address("192.0.2.2"))
        self.issuer, self.server_key, self.client_key = [ec.generate_private_key(ec.SECP256R1()) for _ in range(3)]
        with patch("phone_invite.datetime") as clock:
            clock.now.return_value = self.created
            self.ca = _certificate("Clients CA", self.issuer.public_key(), self.issuer, _name("Clients CA"), None)
            self.server = self.new_server()
            self.client = self.new_client()
        self.clock = patch("phone_invite.datetime")
        self.clock.start().now.return_value = self.now
        self.addCleanup(self.clock.stop)

    def new_server(self, addresses=None):
        return _certificate("ESP", self.server_key.public_key(), self.server_key,
                            _name("ESP"), EKU.SERVER_AUTH, addresses or self.addresses)

    def new_client(self, key=None, issuer=None, usage=EKU.CLIENT_AUTH):
        return _certificate("Phone", (key or self.client_key).public_key(), issuer or self.issuer,
                            self.ca.subject, usage)

    def test_schedule_boundaries_and_first_expiry(self):
        args = (self.new_server(), self.client, self.ca)
        due = self.created + timedelta(days=335)
        self.assertEqual(schedule(*args, due).status, "blocked")  # future server
        plan = schedule(*args, self.now)
        self.assertEqual(plan.remind_at, due)
        self.assertEqual(plan.status, "due")
        self.assertEqual(schedule(*args, plan.expires_at).status, "blocked")
        args = (self.server, self.client, self.ca)
        self.assertEqual(schedule(*args, due - timedelta(seconds=1)).status, "current")
        self.assertEqual(schedule(*args, due).status, "due")
        with self.assertRaises(ValueError):
            schedule(*args, due.replace(tzinfo=None))

    def test_valid_same_key_overlap(self):
        self.assertTrue(eligible(self.server, self.new_server(), self.now))
        self.assertTrue(eligible(self.client, self.new_client(), self.now, client_ca=self.ca))

    def test_reject_different_keys_role_issuer_or_pin_addresses(self):
        another = ec.generate_private_key(ec.SECP256R1())
        for cert in (self.new_client(key=another), self.new_client(issuer=another),
                     self.new_client(usage=EKU.SERVER_AUTH)):
            self.assertFalse(eligible(self.client, cert, self.now, client_ca=self.ca))
        changed = (self.addresses[0], IPv4Address("192.0.2.3"))
        self.assertFalse(eligible(self.server, self.new_server(changed), self.now))

    def test_reject_replay_gap_and_expired_identity(self):
        self.assertFalse(eligible(self.server, self.server, self.now))
        self.assertFalse(eligible(self.server, self.new_server(), self.created))
        self.assertFalse(eligible(self.server, self.new_server(), self.created + timedelta(days=365)))


if __name__ == "__main__":
    unittest.main()
