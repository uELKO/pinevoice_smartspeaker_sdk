#!/usr/bin/env python3
"""Offer a firmware image over HTTP for a PineVoice OTA update.

Prints the command to send, then serves exactly one download:
  - MQTT:    publish it to pinevoice/<mac>/ota/set (do not retain)
  - console: ota <url> <sha256>   (--console COM3 sends it, needs pyserial)
"""
import argparse
import hashlib
import http.server
import pathlib
import socket
import sys

ROOT = pathlib.Path(__file__).resolve().parent
DEFAULT = ROOT / "flashtool/chips/bl606p/ota/FW_OTA.bin"

ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
ap.add_argument("device", help="IP address of the PineVoice")
ap.add_argument("image", nargs="?", type=pathlib.Path, default=DEFAULT)
ap.add_argument("--port", type=int, default=8606)
ap.add_argument("--console", help="serial port to send the command to")
ap.add_argument("--timeout", type=int, default=300, help="seconds to wait for the download")
args = ap.parse_args()

data = args.image.read_bytes()
if data[:4] != b"BFNP":
    sys.exit(f"{args.image} is not a firmware image (expected FW_OTA.bin)")
digest = hashlib.sha256(data).hexdigest()

# The local address the device can reach us at.
with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
    s.connect((args.device, 9))
    host = s.getsockname()[0]


class Handler(http.server.BaseHTTPRequestHandler):
    done = False

    def do_GET(self):
        if self.client_address[0] != args.device or self.path != "/FW_OTA.bin":
            self.send_error(404)
            return
        self.send_response(200)
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)
        Handler.done = True


class Server(http.server.HTTPServer):
    def handle_timeout(self):
        sys.exit("timeout: the device did not download the image")


server = Server((host, args.port), Handler)
server.timeout = args.timeout
command = f"http://{host}:{args.port}/FW_OTA.bin {digest}"
print(f"{args.image} ({len(data)} bytes)\n{command}", flush=True)

if args.console:
    import serial

    port = serial.Serial(args.console, 2000000, timeout=1)  # asserts DTR/RTS, the console needs it
    port.write(f"\r\nota {command}\r\n".encode())
    port.close()

while not Handler.done:
    server.handle_request()
print("image delivered, the device now verifies, writes and reboots")
