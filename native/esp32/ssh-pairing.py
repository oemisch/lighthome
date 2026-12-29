#!/usr/bin/env python3
"""Use the LightHome ESP pairing API from a trusted host over an SSH PTY."""

import argparse
import getpass
import http.client
import ipaddress
import json
import os
import re
import secrets
import ssl
import stat
import sys
import warnings


PORT = 8443
MAX_RESPONSE = 32 * 1024
MAX_NODE = 0xFFFFFFEFFFFFFFFF
TOKEN = re.compile(r"[0-9a-f]{32}", re.ASCII)
DIGEST = re.compile(r"[0-9a-f]{64}", re.ASCII)
ROLE = re.compile(r"[a-z][a-z0-9-]{0,39}", re.ASCII)
ERROR_CODE = re.compile(r"[a-z][a-z0-9_]{0,63}", re.ASCII)
SECRET_FIELDS = {"qr", "ssid", "password", "dataset"}


class BridgeError(Exception):
    """A fixed error message safe to display."""


class ArgumentParser(argparse.ArgumentParser):
    def error(self, _message):
        super().error("invalid arguments; run --help. Use the hidden prompts for setup material.")


def match_arg(pattern):
    def parse(value):
        if not pattern.fullmatch(value):
            raise argparse.ArgumentTypeError("invalid format")
        return value

    return parse


def bounded_decimal(minimum, maximum):
    def parse(value):
        if (not re.fullmatch(r"0|[1-9][0-9]{0,19}", value, re.ASCII)
                or not minimum <= int(value) <= maximum):
            raise argparse.ArgumentTypeError("invalid number")
        return value

    return parse


def operation_argument(parser):
    parser.add_argument("--id", type=match_arg(TOKEN), help="reuse a previously generated operation ID")


def parser_for_cli():
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("--host", required=True, help="ESP hostname or address covered by its TLS certificate")
    parser.add_argument("--port", type=bounded_decimal(1, 65535), default=str(PORT))
    parser.add_argument("--trust", required=True, help="dedicated trust PEM for the ESP server")
    parser.add_argument("--cert", required=True, help="dedicated administrator client certificate PEM")
    parser.add_argument("--key", required=True, help="owner-only administrator client key PEM")
    commands = parser.add_subparsers(dest="action", required=True)

    pair = commands.add_parser("pair", help="start pairing from a hidden QR prompt")
    pair.add_argument("mode", choices=("network", "wifi", "thread"))
    operation_argument(pair)
    for action in ("status", "cancel"):
        commands.add_parser(action).add_argument("id", type=match_arg(TOKEN))
    for action in ("inspect", "reconcile"):
        op = commands.add_parser(action)
        operation_argument(op)
        op.add_argument("node", type=bounded_decimal(1, MAX_NODE))
    commands.add_parser("peers")
    commands.add_parser("config")

    plan = commands.add_parser("plan", help="review a registration before applying")
    plan.add_argument("revision", type=bounded_decimal(0, 2**64 - 1))
    plan.add_argument("node", type=bounded_decimal(1, MAX_NODE))
    plan.add_argument("endpoint", type=bounded_decimal(1, 65535))
    plan.add_argument("profile", choices=("white", "level", "outlet", "rgb"))
    plan.add_argument("name", type=match_arg(ROLE), help="topology role ID")
    plan.add_argument("inspection", type=match_arg(TOKEN), help="successful inspection operation ID")
    apply = commands.add_parser("apply", help="apply the reviewed digest at the expected revision")
    apply.add_argument("revision", type=bounded_decimal(0, 2**64 - 1))
    apply.add_argument("digest", type=match_arg(DIGEST))
    return parser


def hidden(prompt):
    with warnings.catch_warnings():
        warnings.simplefilter("error", getpass.GetPassWarning)
        try:
            return getpass.getpass(prompt + " (hidden; Ctrl-C cancels): ")
        except getpass.GetPassWarning:
            raise BridgeError("A terminal with hidden input is required. Allocate an SSH PTY.") from None


def pairing_body(mode, operation_id):
    qr = hidden("Matter QR payload")
    if not re.fullmatch(r"MT:[0-9A-Z.-]{1,252}", qr, re.ASCII):
        raise BridgeError("Expected a single Matter QR payload.")
    body = {"id": operation_id, "mode": mode, "qr": qr}
    if mode == "wifi":
        ssid = hidden("Accessory Wi-Fi SSID")
        password = hidden("Accessory Wi-Fi password")
        if (not 1 <= len(ssid.encode("utf-8")) <= 32 or not ssid.isprintable()
                or not re.fullmatch(r"[ -~]{8,63}|[0-9a-fA-F]{64}", password, re.ASCII)):
            raise BridgeError("Invalid Wi-Fi SSID or personal-network password format.")
        body.update(ssid=ssid, password=password)
    if mode == "thread":
        dataset = hidden("Thread Active Operational Dataset (hex)")
        if not re.fullmatch(r"(?:[0-9a-fA-F]{2}){1,254}", dataset, re.ASCII):
            raise BridgeError("Expected the complete Thread Active Operational Dataset in hex.")
        body["dataset"] = dataset
    return body


def request_for(args):
    action = args.action
    if action in ("pair", "inspect", "reconcile"):
        operation_id = args.id or secrets.token_hex(16)
        # Show the public ID before collecting input or making a request.
        print(f"Operation ID {operation_id}", file=sys.stderr, flush=True)
        if action == "pair":
            return "POST", "/v1/pair", pairing_body(args.mode, operation_id)
        return "POST", f"/v1/{action}", {"id": operation_id, "node": args.node}
    if action == "status":
        return "GET", f"/v1/operation?id={args.id}", None
    if action == "cancel":
        return "POST", "/v1/cancel", {"id": args.id}
    if action in ("peers", "config"):
        return "GET", f"/v1/{action}", None
    if action == "plan":
        return "POST", "/v1/register/plan", {
            "revision": args.revision, "node": args.node, "endpoint": int(args.endpoint),
            "profile": args.profile, "name": args.name, "inspection": args.inspection,
        }
    return "POST", "/v1/register/apply", {"revision": args.revision, "digest": args.digest}


def tls_context(args):
    key = os.stat(args.key, follow_symlinks=False)
    if not stat.S_ISREG(key.st_mode) or key.st_uid != os.geteuid() or key.st_mode & 0o077:
        raise BridgeError("The administrator key must be an owner-only regular file.")
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    context.minimum_version = ssl.TLSVersion.TLSv1_2
    if ssl.HAS_NEVER_CHECK_COMMON_NAME:
        context.hostname_checks_common_name = False
    if hasattr(ssl, "VERIFY_X509_PARTIAL_CHAIN"):
        context.verify_flags |= ssl.VERIFY_X509_PARTIAL_CHAIN
    context.load_verify_locations(cafile=args.trust)
    context.load_cert_chain(args.cert, args.key, password=lambda: hidden("Client key passphrase"))
    return context


def require_server_san(connection, host):
    # Some platforms cannot disable Common Name fallback in SSLContext. The
    # TLS handshake has already checked the name. Require a SAN of its type.
    try:
        ipaddress.ip_address(host)
    except ValueError:
        identity = "DNS"
    else:
        identity = "IP Address"
    certificate = connection.sock.getpeercert()
    if not any(kind == identity for kind, _ in certificate.get("subjectAltName", ())):
        raise BridgeError("The ESP certificate must cover the host in its Subject Alternative Name.")


def public_response(value, protected):
    if isinstance(value, dict):
        return all(key.casefold() not in SECRET_FIELDS and public_response(key, protected)
                   and public_response(item, protected) for key, item in value.items())
    if isinstance(value, list):
        return all(public_response(item, protected) for item in value)
    if isinstance(value, str):
        return "MT:" not in value and not any(
            secret == value or (len(secret) >= 8 and secret in value) for secret in protected
        )
    return True


def exchange(connection, method, path, body):
    headers = {"Accept": "application/json"}
    encoded = None
    if body is not None:
        headers["Content-Type"] = "application/json"
        encoded = json.dumps(body, separators=(",", ":"), ensure_ascii=False).encode("utf-8")
    connection.request(method, path, body=encoded, headers=headers)
    response = connection.getresponse()
    media_type = response.getheader("Content-Type", "").partition(";")[0].strip().lower()
    if media_type != "application/json":
        raise BridgeError("The ESP returned an unexpected response type.")
    raw = response.read(MAX_RESPONSE + 1)
    if len(raw) > MAX_RESPONSE:
        raise BridgeError("The ESP response exceeded the size limit.")
    value = json.loads(raw)
    protected = [body[key] for key in ("password", "dataset") if body and key in body]
    if not isinstance(value, dict) or not public_response(value, protected):
        raise BridgeError("The ESP returned an unsafe or invalid response.")
    if not 200 <= response.status < 300:
        error = value.get("error")
        if isinstance(error, str) and ERROR_CODE.fullmatch(error):
            raise BridgeError(f"The ESP rejected the request (HTTP {response.status}, {error}).")
        raise BridgeError(f"The ESP rejected the request (HTTP {response.status}).")
    return value


def main(argv=None):
    args = parser_for_cli().parse_args(argv)
    try:
        context = tls_context(args)
        request = request_for(args)
        connection = http.client.HTTPSConnection(args.host, int(args.port), context=context, timeout=15)
        try:
            connection.connect()
            require_server_san(connection, args.host)
            print(json.dumps(exchange(connection, *request), separators=(",", ":")))
        finally:
            connection.close()
    except BridgeError as error:
        print(error, file=sys.stderr)
        return 1
    except ssl.SSLCertVerificationError:
        print("ESP TLS identity verification failed. Check the trusted certificate and host name.", file=sys.stderr)
        return 1
    except KeyboardInterrupt:
        print("Cancelled locally. Use status with the operation ID if a request may already have reached the ESP.",
              file=sys.stderr)
        return 130
    except (OSError, EOFError, ValueError, RecursionError, http.client.HTTPException):
        print("ESP request failed. Check connection and client credentials. "
              "Use status with the operation ID before repeating a start.", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
