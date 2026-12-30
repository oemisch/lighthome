"""Build-local compatibility fix for rs-matter-transport 0.5.1. Never edit Cargo's cache."""
import hashlib
import os
from pathlib import Path
import subprocess
import sys
import tarfile

PACKAGE = "rs-matter-transport-0.5.1"
DIGEST = "4305700910d4a605b1db6bf798ba0cc3972bfe25dbe8ecb519a9b00ef35b9688"
ORIGINAL = """                return session.post_recv(&packet.peer, &packet.header);"""
REPLACEMENT = """                let received = session.post_recv(&packet.peer, &packet.header);
                // The authenticated CASE peer may retire this session even
                // without a pending exchange. Keep all other NoExchange errors.
                // post_recv has already checked the received message counter.
                if matches!(received.as_ref().map_err(Error::code), Err(ErrorCode::NoExchange))
                    && matches!(session.get_session_mode(), SessionMode::Case { .. })
                    && packet.header.plain.is_encrypted()
                    && packet.header.proto.is_initiator()
                    && MessageMeta::from(&packet.header.proto).is_sc_status()
                    && Self::is_sc_status_code(
                        &mut packet.buf[packet.payload_start..], SCStatusCodes::CloseSession,
                    )
                {
                    // Delegate to the existing CloseSession branch in handle_rx_packet.
                    // Never create a new application exchange for this report.
                    return Ok(false);
                }
                return received;"""


def prepare(root, cargo):
    home = Path(os.environ.get("CARGO_HOME", Path.home() / ".cargo"))
    source = home / "registry" / "cache" / "index.crates.io-1949cf8c6b5b557f" / (PACKAGE + ".crate")
    if not source.exists():
        manifest = Path(__file__).parent / "rules" / "Cargo.toml"
        subprocess.run([cargo, "fetch", "--locked", "--manifest-path", str(manifest),
                        "--target", "riscv32imac-unknown-none-elf"], check=True)
    if hashlib.sha256(source.read_bytes()).hexdigest() != DIGEST:
        raise ValueError("Unexpected transport archive")
    with tarfile.open(source, "r:gz") as archive:
        for member in archive:
            if not member.isfile():
                continue
            relative = Path(member.name).relative_to(PACKAGE)
            if ".." in relative.parts:
                raise ValueError("Invalid archive member")
            out = root / relative
            data = archive.extractfile(member).read()
            if relative == Path("src/lib.rs"):
                text = data.decode()
                if text.count("\n" + ORIGINAL + "\n") != 1:
                    raise ValueError("Unexpected receive path")
                data = text.replace("\n" + ORIGINAL + "\n", "\n" + REPLACEMENT + "\n").encode()
            if not out.exists() or out.read_bytes() != data:
                out.parent.mkdir(parents=True, exist_ok=True)
                out.write_bytes(data)


# Report the numeric failure returned by the library, before it
# collapses Busy and InvalidParameter into ErrorCode::Invalid. Return the
# existing Busy error for an explicit Busy report so a caller can back off.
# All failures remain failures. No changes to authentication or attestation.
def prepare_status(root):
    package = "rs-matter-sc-0.5.1"
    home = Path(os.environ.get("CARGO_HOME", Path.home() / ".cargo"))
    source = home / "registry/cache/index.crates.io-1949cf8c6b5b557f" / (package + ".crate")
    if hashlib.sha256(source.read_bytes()).hexdigest() != "bc0b396e45dc9d51690cde25343c3a73a6b8e76e62b806e3a41ad241b686ccdc":
        raise ValueError("Unexpected SC archive")
    marker = "fn status_error(status: &StatusReport<'_>) -> Error {"
    status_fn = "fn status_error(status: &StatusReport<'_>, busy_wait: &mut Option<u16>) -> Error {"
    call = "status_error(&status)"
    signature = """    pub async fn perform<M: ScHost>(
        matter: &M,
        mut exchange: Exchange<'_>,
        crypto: &'a C,
        fab_idx: NonZeroU8,
        peer_node_id: u64,
        peer_mrp: Option<&PeerMrpParams>,
    ) -> Result<(), Error> {"""
    wrapper = signature.replace("mut exchange:", "exchange:") + """
        Self::perform_with_busy_wait(
            matter, exchange, crypto, fab_idx, peer_node_id, peer_mrp, &mut None,
        ).await
    }

    /// Like perform, but returns the peer's optional Busy delay for this attempt only.
""" + signature.replace("fn perform<", "fn perform_with_busy_wait<").replace(
        "    ) -> Result", "        busy_wait: &mut Option<u16>,\n    ) -> Result"
    ) + "\n        *busy_wait = None;"
    trace = """
    unsafe extern "C" { fn lh_radio_matter(kind:i32, general:i32, code:i32); }
    if status.proto_id == PROTO_ID_SECURE_CHANNEL as u32 {
        unsafe { lh_radio_matter(21, status.general_code as i32, status.proto_code as i32); }
        if status.general_code == GeneralCode::Busy && status.proto_code == SCStatusCodes::Busy as u16 {
            if let [lo, hi] = status.proto_data {
                *busy_wait = Some(u16::from_le_bytes([*lo, *hi]));
            }
            return ErrorCode::Busy.into();
        }
    }
"""
    with tarfile.open(source, "r:gz") as archive:
        for member in archive:
            if not member.isfile():
                continue
            relative = Path(member.name).relative_to(package)
            if ".." in relative.parts:
                raise ValueError("Invalid archive member")
            out = root / relative
            data = archive.extractfile(member).read()
            if relative == Path("src/case/initiator.rs"):
                text = data.decode()
                if text.count(marker) != 1 or text.count(signature) != 1 or text.count(call) != 2:
                    raise ValueError("Unexpected SC status path")
                text = text.replace(signature, wrapper).replace(call, "status_error(&status, busy_wait)")
                data = text.replace(marker, status_fn + trace).encode()
            if not out.exists() or out.read_bytes() != data:
                out.parent.mkdir(parents=True, exist_ok=True)
                out.write_bytes(data)


if __name__ == "__main__":
    prepare(Path(sys.argv[1]), sys.argv[2])
    prepare_status(Path(sys.argv[1]).with_name("sc-trace"))
