#!/usr/bin/env python3
"""Bridge Bitfocus Companion's Satellite TCP port to the CYD's USB serial port.

Companion listens on TCP (default 127.0.0.1:16622). The ESP32 speaks the same
line protocol over serial, so this forwards bytes both ways and reconnects forever.
"""

import argparse
import socket
import sys
import time

import serial


def open_serial(port, baud):
    ser = serial.Serial()
    ser.port = port
    ser.baudrate = baud
    ser.timeout = 0
    # Keep DTR/RTS low so opening the port does not reset the CYD.
    ser.dtr = False
    ser.rts = False
    ser.open()
    return ser


def run(args):
    while True:
        try:
            ser = open_serial(args.port, args.baud)
        except serial.SerialException as e:
            print(f"serial open failed: {e}", file=sys.stderr)
            time.sleep(2)
            continue

        try:
            sock = socket.create_connection((args.host, args.tcp_port), timeout=5)
        except OSError as e:
            print(f"Companion not reachable at {args.host}:{args.tcp_port}: {e}", file=sys.stderr)
            ser.close()
            time.sleep(2)
            continue

        print(f"bridged {args.host}:{args.tcp_port} <-> {args.port} @ {args.baud}")
        sock.settimeout(0.01)
        try:
            while True:
                try:
                    data = sock.recv(4096)
                    if not data:
                        raise ConnectionError("Companion closed the connection")
                    ser.write(data)
                except socket.timeout:
                    pass
                waiting = ser.in_waiting
                if waiting:
                    sock.sendall(ser.read(waiting))
        except (OSError, serial.SerialException) as e:
            print(f"link lost: {e}", file=sys.stderr)
        finally:
            sock.close()
            ser.close()
        time.sleep(1)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port", default="/dev/ttyUSB0", help="serial device for the CYD")
    ap.add_argument("--baud", type=int, default=921600, help="must match SERIAL_BAUD in the sketch")
    ap.add_argument("--host", default="127.0.0.1", help="host running Companion")
    ap.add_argument("--tcp-port", type=int, default=16622, help="Companion satellite port")
    try:
        run(ap.parse_args())
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
