import argparse
import contextlib
import getpass
import importlib.util
import io
import json
import os
from pathlib import Path
import ssl
import tempfile
import unittest
from unittest.mock import Mock, patch
import warnings


path = Path(__file__).resolve().parents[1] / "ssh-pairing.py"
spec = importlib.util.spec_from_file_location("ssh_pairing", path)
bridge = importlib.util.module_from_spec(spec)
spec.loader.exec_module(bridge)
OPERATION = "1" * 32


class SshPairingTests(unittest.TestCase):
    def cli(self, *args):
        return bridge.parser_for_cli().parse_args([
            "--host", "controller.example", "--trust", "server.pem",
            "--cert", "client.pem", "--key", "client.key", *args,
        ])

    def request(self, *args):
        with contextlib.redirect_stderr(io.StringIO()):
            return bridge.request_for(self.cli(*args))

    def test_sends_hidden_payload_with_stable_operation_id(self):
        # A synthetic string, not an actual Matter setup code.
        qr = "MT:DEMO-PAYLOAD"
        with patch.object(bridge, "hidden", return_value=qr) as prompt:
            method, path, body = self.request("pair", "network", "--id", OPERATION)
        self.assertEqual((method, path), ("POST", "/v1/pair"))
        prompt.assert_called_once_with("Matter QR payload")
        self.assertEqual(body, {"id": OPERATION, "mode": "network", "qr": qr})

    def test_nonhidden_input_fails_without_reading(self):
        def refusing_getpass(_prompt):
            warnings.warn("password input may be echoed", getpass.GetPassWarning)
            self.fail("getpass fallback read terminal input")

        with patch.object(bridge.getpass, "getpass", refusing_getpass):
            with self.assertRaisesRegex(bridge.BridgeError, "SSH PTY"):
                bridge.hidden("Synthetic test prompt")

    def test_recovery_and_registration_use_public_fields(self):
        node = "9007199254740993"
        for action in ("inspect", "reconcile"):
            self.assertEqual(
                self.request(action, node, "--id", OPERATION),
                ("POST", f"/v1/{action}", {"id": OPERATION, "node": node}),
            )
        self.assertEqual(self.request("status", OPERATION), ("GET", f"/v1/operation?id={OPERATION}", None))
        self.assertEqual(self.request("cancel", OPERATION), ("POST", "/v1/cancel", {"id": OPERATION}))
        self.assertEqual(self.request("peers"), ("GET", "/v1/peers", None))
        self.assertEqual(self.request("config"), ("GET", "/v1/config", None))
        self.assertEqual(self.request("plan", "9", node, "1", "white", "test-role", OPERATION), (
            "POST", "/v1/register/plan", {
                "revision": "9", "node": node, "endpoint": 1,
                "profile": "white", "name": "test-role", "inspection": OPERATION,
            },
        ))
        digest = "2" * 64
        self.assertEqual(self.request("apply", "9", digest),
                         ("POST", "/v1/register/apply", {"revision": "9", "digest": digest}))

    def test_unexpected_arguments_are_never_echoed(self):
        with contextlib.redirect_stderr(io.StringIO()) as stderr:
            with self.assertRaises(SystemExit):
                self.cli("pair", "network", "unexpected-sensitive-value")
        self.assertNotIn("unexpected-sensitive-value", stderr.getvalue())

    def test_context_requires_peer_hostname_and_owner_only_client_key(self):
        with tempfile.TemporaryDirectory() as directory:
            key = Path(directory) / "client.key"
            key.touch(mode=0o600)
            args = argparse.Namespace(trust="server.pem", cert="client.pem", key=str(key))
            context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
            self.assertIs(context.verify_mode, ssl.CERT_REQUIRED)
            self.assertTrue(context.check_hostname)
            fake_context = Mock(verify_flags=context.verify_flags)
            with (patch.object(bridge.ssl, "SSLContext", return_value=fake_context) as factory,
                  patch.object(bridge.ssl, "HAS_NEVER_CHECK_COMMON_NAME", True)):
                self.assertIs(bridge.tls_context(args), fake_context)
                factory.assert_called_with(ssl.PROTOCOL_TLS_CLIENT)
                self.assertFalse(fake_context.hostname_checks_common_name)
                fake_context.load_verify_locations.assert_called_once_with(cafile="server.pem")
                self.assertEqual(fake_context.load_cert_chain.call_args.args, ("client.pem", str(key)))
            os.chmod(key, 0o644)
            with self.assertRaisesRegex(bridge.BridgeError, "owner-only"):
                bridge.tls_context(args)

    def test_requires_subject_alt_name_for_both_ip_and_dns(self):
        connection = Mock()
        connection.sock.getpeercert.return_value = {"subjectAltName": (("DNS", "esp.example"),)}
        bridge.require_server_san(connection, "esp.example")
        with self.assertRaisesRegex(bridge.BridgeError, "Subject Alternative Name"):
            bridge.require_server_san(connection, "192.0.2.1")
        connection.sock.getpeercert.return_value = {"subjectAltName": (("IP Address", "192.0.2.1"),)}
        bridge.require_server_san(connection, "192.0.2.1")
        with self.assertRaisesRegex(bridge.BridgeError, "Subject Alternative Name"):
            bridge.require_server_san(connection, "esp.example")

    def connection(self, value, status=200):
        connection = Mock()
        response = connection.getresponse.return_value
        response.getheader.return_value = "application/json; charset=utf-8"
        response.read.return_value = json.dumps(value).encode("utf-8")
        response.status = status
        return connection

    def test_exchange_keeps_setup_material_in_body(self):
        connection = self.connection({"id": OPERATION, "state": "running"}, 202)
        body = {"id": OPERATION, "mode": "network", "qr": "MT:DEMO-PAYLOAD"}
        self.assertEqual(bridge.exchange(connection, "POST", "/v1/pair", body),
                         {"id": OPERATION, "state": "running"})
        args, kwargs = connection.request.call_args
        self.assertEqual(args, ("POST", "/v1/pair"))
        self.assertNotIn("DEMO-PAYLOAD", repr(kwargs["headers"]))
        self.assertEqual(json.loads(kwargs["body"]), body)

    def test_rejects_non_public_response_and_oversize_response(self):
        body = {"password": "simulated-value"}
        for value in ({"wrapped": [{"password": "reflected"}]}, {"error": "simulated-value"}):
            with self.assertRaisesRegex(bridge.BridgeError, "unsafe"):
                bridge.exchange(self.connection(value, 400), "POST", "/v1/pair", body)
        for value in ({"qr": "MT:DEMO-PAYLOAD"}, {"message": "MT:DEMO-PAYLOAD"}):
            with self.assertRaisesRegex(bridge.BridgeError, "unsafe"):
                bridge.exchange(self.connection(value), "GET", "/v1/peers", None)
        with self.assertRaisesRegex(bridge.BridgeError, "size limit"):
            bridge.exchange(self.connection({"message": "a" * bridge.MAX_RESPONSE}), "GET", "/v1/peers", None)


if __name__ == "__main__":
    unittest.main()
