# MioGiapicco devices ESP32 based nvs image generation script
# Copyright (C) 2026  Dawid Kulpa
#
# This program is free software: you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation, either version 3 of the License, or
# (at your option) any later version.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
# GNU General Public License for more details.
#
# You should have received a copy of the GNU General Public License
# along with this program.  If not, see <http://www.gnu.org/licenses/>.
#
# Please feel free to contact me at any time by email <dawidkulpadev@gmail.com>

import argparse
import binascii
import configparser
import csv
import os
import re
import struct
import subprocess
import sys

from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec, utils

try:
    import esptool
    import serial.tools.list_ports
    ESPTOOL_AVAILABLE = True
except ImportError:
    ESPTOOL_AVAILABLE = False

CERT_FORMAT_VERSION = 1
CERT_SIGN_DOMAIN = b"BLELN-CERT-v1"
UNASSIGNED_USER_ID = -1

DEVICE_TYPES = {
    "light": 1,  # bleln::DeviceType::LightController
    "air":   2,  # bleln::DeviceType::AirSensor
    "soil":  3,  # bleln::DeviceType::SoilSensor
}


def load_config(config_path):
    if not os.path.exists(config_path):
        print(f"[Error] Configuration file missing at path: {config_path}")
        sys.exit(1)

    config = configparser.ConfigParser()
    try:
        config.read(config_path)
    except Exception as e:
        print(f"[Error] Failed to read configuration file: {e}")
        sys.exit(1)

    if "nvs" not in config or "tool_path" not in config["nvs"]:
        print(f"[Error] File {config_path} must contain section [nvs] and key 'tool_path'.")
        sys.exit(1)

    return config["nvs"]


def int_to_bytes(val, length=32):
    return val.to_bytes(length, byteorder="big")


def to_hex(b):
    return binascii.hexlify(b).decode("utf-8")


def load_pem_private_key(filename):
    try:
        with open(filename, "rb") as f:
            private_key = serialization.load_pem_private_key(f.read(), password=None)
            if not isinstance(private_key.curve, ec.SECP256R1):
                raise ValueError("Key must be on the SECP256R1 (P-256) curve")
            return private_key
    except Exception as e:
        print(f"[Error] Loading PEM key {filename}: {e}")
        sys.exit(1)


def build_cert_tbs(generation: int, device_type: int, flags: int,
                   user_id: int, mac_raw: bytes, pubkey_raw: bytes) -> bytes:
    if len(mac_raw) != 6:
        raise ValueError("MAC must be 6 bytes")
    if len(pubkey_raw) != 64:
        raise ValueError("Device public key must be 64 bytes (X||Y)")

    tbs = struct.pack(
        "<BBBBi6s64s",
        CERT_FORMAT_VERSION,
        generation,
        device_type,
        flags,
        user_id,
        mac_raw,
        pubkey_raw,
    )
    assert len(tbs) == 78
    return tbs


def run_nvs_generator(tool_path, csv_path, bin_path, size):
    if not os.path.exists(tool_path):
        print(f"[Error] NVS tool not found at path: {tool_path}")
        sys.exit(1)

    cmd = [sys.executable, tool_path, "generate", csv_path, bin_path, size]
    print("[*] Generating NVS binary...")
    print(f"    Command: {' '.join(cmd)}")

    try:
        subprocess.check_call(cmd)
        print(f"[+] Success! Generated binary file: {bin_path}")
    except subprocess.CalledProcessError as e:
        print(f"[Error] NVS generator returned error: {e}")
        sys.exit(1)


def get_mac_from_device(port=None):
    if not ESPTOOL_AVAILABLE:
        print("[Error] 'esptool' library not found. Install it via: pip install esptool")
        sys.exit(1)

    if port is None:
        ports = list(serial.tools.list_ports.comports())
        esp_ports = [p.device for p in ports if "USB" in p.description or "USB" in p.hwid]
        if esp_ports:
            port = esp_ports[0]
        elif ports:
            port = ports[0].device
        else:
            print("[Error] No serial ports found. Connect ESP32 or specify --port.")
            sys.exit(1)
        print(f"[*] Auto-detected port: {port}")

    print(f"[*] Connecting to ESP32 on {port}...")
    try:
        esp = esptool.detect_chip(port, baud=115200)
        print(f"    Connected to: {esp.get_chip_description()}")

        mac_raw = esp.read_mac()
        if isinstance(mac_raw, (tuple, list)):
            mac_bytes = bytes(mac_raw)
        elif isinstance(mac_raw, str):
            mac_bytes = binascii.unhexlify(mac_raw.replace(":", ""))
        else:
            mac_bytes = bytes(mac_raw)

        hex_mac = binascii.hexlify(mac_bytes).decode("utf-8")
        print(f"    Read MAC Address: {hex_mac}")

        esp.hard_reset()
        esp._port.close()
        return hex_mac
    except Exception as e:
        print(f"[Error] Failed to communicate with ESP32: {e}")
        print("    Try holding the BOOT button on the ESP32 while running the script.")
        sys.exit(1)


def main():
    parser = argparse.ArgumentParser(description="Key and NVS image generator for BLELN v1 (ESP32)")
    parser.add_argument("--ca_key", required=True, help="Path to ca_key.pem file")

    group = parser.add_mutually_exclusive_group(required=True)
    group.add_argument("--mac", help="Manual MAC address (AA:BB:CC:DD:EE:FF)")
    group.add_argument("--read_mac", action="store_true", help="Read MAC address directly from connected ESP32")

    parser.add_argument("--device_type", choices=list(DEVICE_TYPES.keys()), default="light",
                        help="Device type embedded in certificate (default: light)")
    parser.add_argument("--generation", type=int, default=2,
                        help="Product hardware generation 0..255 (default: 2)")
    parser.add_argument("--port", required=False, help="Serial port for ESP32 (e.g. COM3, /dev/ttyUSB0)")
    parser.add_argument("--out", required=False, help="Optional output filename (without extension)")
    parser.add_argument("--config", required=False, default="./config.ini",
                        help="Path to configuration file (default: ./config.ini)")

    args = parser.parse_args()

    if not (0 <= args.generation <= 255):
        print("[Error] --generation must be in range 0..255")
        sys.exit(1)

    print(f"[*] Loading configuration from: {args.config}")
    nvs_config = load_config(args.config)
    nvs_tool = nvs_config["tool_path"]
    nvs_size = nvs_config.get("partition_size", "0x5000")

    mac_input = get_mac_from_device(args.port) if args.read_mac else args.mac
    clean_mac_hex = re.sub(r"[^a-fA-F0-9]", "", mac_input).lower()

    if len(clean_mac_hex) != 12:
        print(f"[Error] Invalid MAC address format or length (got {len(clean_mac_hex)} hex chars).")
        sys.exit(1)

    mac_raw_bytes = binascii.unhexlify(clean_mac_hex)
    base_name = os.path.splitext(args.out)[0] if args.out else clean_mac_hex
    csv_filename = f"{base_name}.csv"
    bin_filename = f"{base_name}.bin"

    device_type_id = DEVICE_TYPES[args.device_type]
    print(f"--- Generating BLELN v1 keys for MAC={clean_mac_hex}, type={args.device_type}({device_type_id}), gen={args.generation} ---")

    # Klucz producenta (CA)
    manu_priv_key = load_pem_private_key(args.ca_key)
    manu_pub_key = manu_priv_key.public_key()
    manu_pub_nums = manu_pub_key.public_numbers()
    manu_pub_bytes = int_to_bytes(manu_pub_nums.x) + int_to_bytes(manu_pub_nums.y)

    # Klucz urządzenia (P-256)
    dev_priv_key = ec.generate_private_key(ec.SECP256R1())
    dev_priv_bytes = int_to_bytes(dev_priv_key.private_numbers().private_value)
    dev_pub_nums = dev_priv_key.public_key().public_numbers()
    dev_pub_bytes = int_to_bytes(dev_pub_nums.x) + int_to_bytes(dev_pub_nums.y)

    # Binarny TBS (78 B) i podpis z domeną "BLELN-CERT-v1"
    tbs_bytes = build_cert_tbs(
        generation=args.generation,
        device_type=device_type_id,
        flags=0,
        user_id=UNASSIGNED_USER_ID,
        mac_raw=mac_raw_bytes,
        pubkey_raw=dev_pub_bytes,
    )
    data_to_sign = CERT_SIGN_DOMAIN + tbs_bytes

    signature_der = manu_priv_key.sign(data_to_sign, ec.ECDSA(hashes.SHA256()))
    # Lokalna weryfikacja podpisu przed zapisem do NVS
    manu_pub_key.verify(signature_der, data_to_sign, ec.ECDSA(hashes.SHA256()))

    r, s = utils.decode_dss_signature(signature_der)
    signature_raw = int_to_bytes(r) + int_to_bytes(s)

    print(f"[*] TBS (78 B) hex:       {to_hex(tbs_bytes)}")
    print(f"[*] Signature (64 B) hex: {to_hex(signature_raw)}")

    csv_rows = [
        ["key", "type", "encoding", "value"],
        ["cert", "namespace", "", ""],
        ["pc_sign", "data", "hex2bin", to_hex(signature_raw)],
        ["manu_pub", "data", "hex2bin", to_hex(manu_pub_bytes)],
        ["dev_priv", "data", "hex2bin", to_hex(dev_priv_bytes)],
        ["dev_pub", "data", "hex2bin", to_hex(dev_pub_bytes)],
        ["id", "namespace", "", ""],
        ["uid", "data", "string", str(UNASSIGNED_USER_ID)],
        ["cert_sign", "data", "hex2bin", to_hex(signature_raw)],
    ]

    try:
        with open(csv_filename, "w", newline="") as csvfile:
            writer = csv.writer(csvfile, quoting=csv.QUOTE_MINIMAL)
            writer.writerows(csv_rows)
        print(f"[+] Created CSV: {csv_filename}")
    except Exception as e:
        print(f"[Error] Failed to write CSV: {e}")
        sys.exit(1)

    run_nvs_generator(nvs_tool, csv_filename, bin_filename, nvs_size)


if __name__ == "__main__":
    main()