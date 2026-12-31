"""Check the bridge's USB passthrough without a panel.

Disconnect the board from the panel, join GP5 to GP6 with a jumper, then run:

    python tools/passthrough_loopback.py COM7

It knocks like the panel updater, waits for the echo, then sends updater-sized
blocks at several baud rates and checks that every byte comes back unchanged.
Needs pyserial.
"""

import os
import sys
import time

import serial

KNOCK = bytes.fromhex("7e010001f1e17e")
# A 4 KB write frame, and the worst case where every byte is escaped.
SIZES = (1, 64, 2055, 4110, 8300)
BAUDS = (9600, 19200, 38400, 57600, 115200, 230400, 460800, 921600)


def read_exact(port, size, timeout):
    data = bytearray()
    deadline = time.monotonic() + timeout
    while len(data) < size and time.monotonic() < deadline:
        data += port.read(size - len(data))
    return bytes(data)


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    with serial.Serial(sys.argv[1], 115200, timeout=0.03) as port:
        seen = bytearray()
        deadline = time.monotonic() + 15
        while KNOCK not in seen:
            if time.monotonic() > deadline:
                sys.exit("FAIL: no echo. Is GP5 joined to GP6, and is this "
                         "a USB passthrough build?")
            port.write(KNOCK)
            seen += port.read(256)
        while port.read(4096):
            pass
        print("Passthrough started (blue LED).")

        failures = 0
        for baud in BAUDS:
            port.baudrate = baud
            time.sleep(0.1)
            started = time.monotonic()
            bad = 0
            for size in SIZES:
                block = os.urandom(size)
                port.write(block)
                if read_exact(port, size, 2 + size * 12 / baud) != block:
                    bad += 1
                    while port.read(4096):
                        pass
            failures += bad
            # A rate that was not applied would finish too fast or too slowly.
            expected = sum(SIZES) * 10 / baud
            print(f"  {baud:6} baud: {'ok' if not bad else f'{bad} DAMAGED'}, "
                  f"{time.monotonic() - started:.2f} s "
                  f"(line time {expected:.2f} s)")
    if failures:
        sys.exit(f"FAIL: {failures} block(s) damaged.")
    print("PASS: every byte came back unchanged.")


if __name__ == "__main__":
    main()
