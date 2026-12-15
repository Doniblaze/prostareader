"""Exercise the simulated reader through a loopback-only guest port forward."""

import argparse
import http.client
import json
import math
import sys


CASES = (
    (0, "PASS"),
    (1, "STRIP_NOT_FILLED"),
    (2, "CONTROL_ELECTRODE_SIGNAL"),
    (3, "BASELINE_DRIFT"),
    (4, "ELECTRODE_DEFECT"),
    (0, "PASS"),
)


def fetch(port, path):
    connection = http.client.HTTPConnection("127.0.0.1", port, timeout=12)
    try:
        connection.request("GET", path)
        response = connection.getresponse()
        if response.status != 200:
            raise ValueError(f"HTTP {response.status} for {path}")
        return json.load(response)
    finally:
        connection.close()


def check(data, previous_id, expected):
    if data["scan_id"] != previous_id + 1:
        raise ValueError(f"expected scan {previous_id + 1}, got {data['scan_id']}")
    if data["qc"] != expected:
        raise ValueError(f"expected {expected}, got {data['qc']}")
    if len(data["curves"]) != 3 or any(len(channel) != 100 for channel in data["curves"]):
        raise ValueError("incomplete raw scan")
    if expected == "PASS":
        if data["band"] == "INVALID" or not (0 < data["fpsa"] <= data["tpsa"] < math.inf):
            raise ValueError("missing result for valid simulated strip")
    elif data["band"] != "INVALID" or any(data[key] != -1 for key in ("tpsa", "fpsa", "pct_free")):
        raise ValueError("rejected strip produced a result")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", type=int, default=18080)
    args = parser.parse_args()
    previous_id = fetch(args.port, "/status")["scan_id"]
    for fault, expected in CASES:
        data = fetch(args.port, f"/scan?tpsa=6.5&fpsa=0.9&age=58&fault={fault}")
        print(f"scan={data['scan_id']} fault={fault} qc={data['qc']} "
              f"band={data['band']} jitter_max_us={data['jitter_max_us']}", flush=True)
        check(data, previous_id, expected)
        previous_id = data["scan_id"]
    print("PASS: six fresh scans, four rejections, valid result after rejection")


if __name__ == "__main__":
    try:
        main()
    except (OSError, http.client.HTTPException, ValueError, KeyError, TypeError) as error:
        sys.exit(f"FAIL: {error}")
