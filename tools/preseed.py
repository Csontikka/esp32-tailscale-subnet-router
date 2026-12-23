#!/usr/bin/env python3
"""Build a settings image so a router comes up configured on its first boot.

    pip install esp-idf-nvs-partition-gen
    python tools/preseed.py settings.json --factory factory-full.bin

Writes nvs.bin (the settings partition, for offset 0x9000) and, with --factory,
preseeded-full.bin: the release's factory-full.bin with the settings in place,
to be flashed at offset 0x0 in one step:

    esptool --chip esp32s3 write_flash 0x0 preseeded-full.bin

settings.json (only wifi_ssid and auth_key are required):

    {
      "wifi_ssid": "HomeNet",
      "wifi_password": "secret-password",
      "auth_key": "tskey-auth-...",
      "login_server": "",
      "hostname": "esp-router",
      "advertise_routes": "192.168.1.0/24",
      "ap_ssid": "ESP32-Router",
      "ap_password": "another-password"
    }

Both output files hold the Wi-Fi password and the auth key in plain text.
Use a one-time or short-lived auth key and delete the files after flashing.
"""
import argparse
import csv
import json
import os
import subprocess
import sys
import tempfile

NVS_OFFSET = 0x9000
NVS_SIZE = 0x10000
NAMESPACE = "tsr"

# settings.json name -> (NVS key, longest value in bytes)
STRINGS = {
    "wifi_ssid": ("ssid", 32),
    "wifi_password": ("passwd", 64),
    "auth_key": ("ts_authkey", 255),
    "login_server": ("ts_login", 255),
    "hostname": ("ts_hostname", 63),
    "advertise_routes": ("ts_routes", 255),
    "ap_ssid": ("ap_ssid", 32),
    "ap_password": ("ap_passwd", 64),
}


def fail(msg):
    sys.exit("preseed: " + msg)


def rows_from(settings):
    unknown = sorted(set(settings) - set(STRINGS))
    if unknown:
        fail("unknown setting(s): " + ", ".join(unknown))
    for need in ("wifi_ssid", "auth_key"):
        if not str(settings.get(need, "")).strip():
            fail(need + " is required")
    for name in ("wifi_password", "ap_password"):
        value = settings.get(name, "")
        if value and len(value.encode()) < 8:
            fail(name + " must be at least 8 characters, or empty for an open network")
    rows = [("key", "type", "encoding", "value"), (NAMESPACE, "namespace", "", "")]
    for name, (key, limit) in STRINGS.items():
        value = settings.get(name, "")
        if not isinstance(value, str):
            fail(name + " must be a string")
        if value == "":
            continue
        if len(value.encode()) > limit:
            fail("%s is longer than %d bytes" % (name, limit))
        if "\n" in value or "\r" in value:
            fail(name + " contains a line break")
        rows.append((key, "data", "string", value))
    rows.append(("ts_enabled", "data", "i32", "1"))
    return rows


def main():
    ap = argparse.ArgumentParser(description="Build a preseeded settings image.")
    ap.add_argument("settings", help="settings.json")
    ap.add_argument("--factory", help="factory-full.bin of the release to put the settings into")
    ap.add_argument("--outdir", default=".", help="where to write the result (default: here)")
    args = ap.parse_args()

    with open(args.settings, encoding="utf-8-sig") as f:
        settings = json.load(f)
    if not isinstance(settings, dict):
        fail("settings.json must hold one object")
    rows = rows_from(settings)

    os.makedirs(args.outdir, exist_ok=True)
    nvs_path = os.path.abspath(os.path.join(args.outdir, "nvs.bin"))
    fd, csv_path = tempfile.mkstemp(suffix=".csv")
    try:
        with os.fdopen(fd, "w", encoding="utf-8", newline="") as f:
            csv.writer(f).writerows(rows)
        r = subprocess.run([sys.executable, "-m", "esp_idf_nvs_partition_gen", "generate",
                            csv_path, nvs_path, hex(NVS_SIZE)], capture_output=True, text=True)
    finally:
        os.remove(csv_path)   # it holds the secrets
    if r.returncode != 0:
        if "No module named" in r.stderr:
            fail("run  pip install esp-idf-nvs-partition-gen  first")
        fail("the image generator failed:\n" + r.stderr.strip())
    nvs = open(nvs_path, "rb").read()
    if len(nvs) != NVS_SIZE:
        fail("unexpected settings image size %d" % len(nvs))
    print("wrote", nvs_path, "- flash at", hex(NVS_OFFSET))

    if args.factory:
        image = bytearray(open(args.factory, "rb").read())
        if len(image) < 0x20000 or image[0] != 0xE9:
            fail(args.factory + " does not look like a factory-full.bin")
        image[NVS_OFFSET:NVS_OFFSET + NVS_SIZE] = nvs
        full_path = os.path.abspath(os.path.join(args.outdir, "preseeded-full.bin"))
        open(full_path, "wb").write(image)
        print("wrote", full_path, "- flash at 0x0")
    print("Both files contain the Wi-Fi password and the auth key in plain text.")


if __name__ == "__main__":
    main()
