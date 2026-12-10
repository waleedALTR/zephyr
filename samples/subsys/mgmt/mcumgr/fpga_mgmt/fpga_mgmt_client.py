#!/usr/bin/env python3
# Copyright (c) 2026, Altera Corporation.
# SPDX-License-Identifier: Apache-2.0

"""Client for the MCUmgr FPGA management group over the SMP serial transport."""

import argparse
import base64
import binascii
import struct
import sys
import time

import cbor2
import serial

GROUP_FPGA = 62

CMD_UPLOAD = 0
CMD_LIST = 1
CMD_ERASE = 2
CMD_LOAD = 3
CMD_STATUS = 4
CMD_BOOT = 5

OP_READ = 0
OP_WRITE = 2

SMP_VERSION_2 = 1
SMP_HEADER = ">BBHHBB"
SMP_HEADER_SIZE = struct.calcsize(SMP_HEADER)

FRAME_START = b"\x06\x09"
FRAME_CONTINUE = b"\x04\x14"
# A frame is at most 127 bytes: 2 bytes of marker, base64 text and a newline
FRAME_TEXT_SIZE = 124

GROUP_ERRORS = (
    "no error",
    "unknown error",
    "invalid slot",
    "invalid length",
    "invalid image",
    "invalid hash",
    "flash open failed",
    "flash write failed",
    "flash erase failed",
    "busy",
    "FPGA not ready",
    "load failed",
    "boot slot not stored",
    "incompatible image",
    "slot holds the image loaded at boot",
)


class SmpError(Exception):
    """A request failed or its response could not be read."""


class SmpSerial:
    """SMP requests and responses over a serial port."""

    def __init__(self, port, baudrate, timeout):
        self.port = serial.Serial(port, baudrate, timeout=timeout)
        self.timeout = timeout
        self.seq = 0

    def _send(self, packet):
        body = packet + struct.pack(">H", binascii.crc_hqx(packet, 0))
        text = base64.b64encode(struct.pack(">H", len(body)) + body)

        marker = FRAME_START
        for pos in range(0, len(text), FRAME_TEXT_SIZE):
            self.port.write(marker + text[pos : pos + FRAME_TEXT_SIZE] + b"\n")
            marker = FRAME_CONTINUE
        self.port.flush()

    def _receive(self):
        data = b""
        marker = FRAME_START
        # Other output of a shared console keeps the lines coming without a response
        deadline = time.monotonic() + self.timeout

        while len(data) < 2 or len(data) < 2 + struct.unpack(">H", data[:2])[0]:
            line = self.port.readline()
            if not line.endswith(b"\n") or time.monotonic() > deadline:
                raise SmpError("no response from the device")
            # A shared console puts its own text between and in front of the frames
            start = line.find(marker)
            if start < 0:
                continue
            try:
                data += base64.b64decode(line[start + len(marker) :].strip(b"\r\n"))
            except binascii.Error as err:
                # Console output can land in the middle of a frame
                raise SmpError("response mixed with other console output") from err
            marker = FRAME_CONTINUE

        packet = data[2:-2]
        if binascii.crc_hqx(packet, 0) != struct.unpack(">H", data[-2:])[0]:
            raise SmpError("response with a bad checksum")

        return packet

    def request(self, operation, command, payload):
        """Send one request to the FPGA management group and return its response map."""
        body = cbor2.dumps(payload)
        self.seq = (self.seq + 1) % 256
        version_op = operation | (SMP_VERSION_2 << 3)
        header = struct.pack(SMP_HEADER, version_op, 0, len(body), GROUP_FPGA, self.seq, command)
        self._send(header + body)

        packet = self._receive()
        _, _, length, group, seq, _ = struct.unpack(SMP_HEADER, packet[:SMP_HEADER_SIZE])
        if group != GROUP_FPGA or seq != self.seq:
            raise SmpError("response to another request")

        response = cbor2.loads(packet[SMP_HEADER_SIZE : SMP_HEADER_SIZE + length])
        check(response)

        return response


def check(response):
    """Raise SmpError if the response reports an error."""
    if response.get("rc", 0) != 0:
        raise SmpError(f"SMP error {response['rc']}")

    err = response.get("err")
    if err is None:
        return
    if err["group"] == GROUP_FPGA and err["rc"] < len(GROUP_ERRORS):
        raise SmpError(GROUP_ERRORS[err["rc"]])
    raise SmpError(f"error {err['rc']} of group {err['group']}")


def cmd_upload(smp, args):
    """Write an image file to an FPGA slot."""
    with open(args.file, "rb") as file:
        image = file.read()

    off = 0
    while off < len(image):
        payload = {"slot": args.slot, "off": off, "data": image[off : off + args.chunk_size]}
        if off == 0:
            payload["len"] = len(image)
        # The response gives the offset the device expects next
        off = smp.request(OP_WRITE, CMD_UPLOAD, payload)["off"]
        print(f"\r{off} of {len(image)} bytes", end="", flush=True)

    print()


def cmd_list(smp, _args):
    """Print the FPGA slots and their images."""
    for slot in smp.request(OP_READ, CMD_LIST, {})["slots"]:
        boot = ", loaded at boot" if slot["boot"] else ""
        if "version" not in slot:
            print(f"slot {slot['slot']}: no valid image{boot}")
            continue
        print(f"slot {slot['slot']}: version {slot['version']}, {slot['len']} bytes{boot}")
        print(f"    hash: {slot['hash'].hex()}")


def cmd_erase(smp, args):
    """Erase an FPGA slot."""
    smp.request(OP_WRITE, CMD_ERASE, {"slot": args.slot})


def cmd_load(smp, args):
    """Load the image in an FPGA slot into the FPGA."""
    smp.request(OP_WRITE, CMD_LOAD, {"slot": args.slot})


def cmd_boot(smp, args):
    """Select the FPGA slot loaded at boot."""
    smp.request(OP_WRITE, CMD_BOOT, {"slot": args.slot})


def cmd_status(smp, _args):
    """Print the FPGA status."""
    status = smp.request(OP_READ, CMD_STATUS, {})
    print(f"active: {'yes' if status['active'] else 'no'}")
    print(f"info: {status['info']}")


def parse_args():
    """Parse the command line."""
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("-p", "--port", required=True, help="serial port of the SMP transport")
    parser.add_argument("-b", "--baudrate", type=int, default=115200, help="baud rate")
    parser.add_argument(
        "-t",
        "--timeout",
        type=float,
        default=30.0,
        help="seconds to wait for a response; a load answers once the FPGA is configured",
    )
    commands = parser.add_subparsers(dest="command", required=True)

    upload = commands.add_parser("upload", help=cmd_upload.__doc__)
    upload.add_argument("slot", type=int, help="FPGA slot")
    upload.add_argument("file", help="FPGA image written by imgtool")
    upload.add_argument(
        "-c", "--chunk-size", type=int, default=512, help="image bytes in one request"
    )
    upload.set_defaults(handler=cmd_upload)

    commands.add_parser("list", help=cmd_list.__doc__).set_defaults(handler=cmd_list)

    erase = commands.add_parser("erase", help=cmd_erase.__doc__)
    erase.add_argument("slot", type=int, help="FPGA slot")
    erase.set_defaults(handler=cmd_erase)

    load = commands.add_parser("load", help=cmd_load.__doc__)
    load.add_argument("slot", type=int, help="FPGA slot")
    load.set_defaults(handler=cmd_load)

    boot = commands.add_parser("boot", help=cmd_boot.__doc__)
    boot.add_argument("slot", type=int, help="FPGA slot")
    boot.set_defaults(handler=cmd_boot)

    commands.add_parser("status", help=cmd_status.__doc__).set_defaults(handler=cmd_status)

    return parser.parse_args()


def main():
    """Run one command of the FPGA management group."""
    args = parse_args()

    try:
        args.handler(SmpSerial(args.port, args.baudrate, args.timeout), args)
    except SmpError as err:
        sys.exit(f"{args.command} failed: {err}")


if __name__ == "__main__":
    main()
