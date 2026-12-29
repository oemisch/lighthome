"""Bounded USB console synchronization for the isolated bench helpers.
Never print arbitrary console data or submit an unknown pending input line.
"""
import sys
import time

PROMPT = b"lighthome> "


def configure_console(port, path):
    # On macOS, clearing DTR then RTS on open pulses native C5 USB reset.
    # Keep pyserial's default pair there, including on repeated connections.
    if sys.platform != "darwin":
        port.dtr = False
        port.rts = False
    port.port = path


def wait_for(port, token, timeout=15):
    deadline = time.monotonic() + timeout
    window = bytearray()
    while time.monotonic() < deadline:
        window.extend(port.read(1))
        if token in window:
            return
        if len(window) > 1024:
            del window[:-512]
    raise TimeoutError("expected console prompt not received")


def synchronize_console(port, idle_confirmed=False):
    # The board may still be waiting for a hidden setup code or credentials
    # from an interrupted session. CR would submit them! Cancel first.
    port.reset_input_buffer()
    port.write(b"\x03")
    port.flush()
    try:
        wait_for(port, PROMPT, timeout=3 if idle_confirmed else 15)
    except TimeoutError:
        # IDF's dumb terminal mode ignores Ctrl-C in the normal REPL.
        # A newline is only safe if the operator actually inspected a blank
        # ordinary prompt before launching this helper.
        if not idle_confirmed:
            raise TimeoutError("no fresh console prompt; inspect blank idle prompt before using --console-idle") from None
        port.write(b"\r")
        port.flush()
        wait_for(port, PROMPT)
