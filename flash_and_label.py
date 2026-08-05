"""
flash_and_label.py  —  Flash USR-DR302 firmware and print MAC label

Workflow:
  1. Read STM32 UID via SWD (device must be connected and powered)
  2. Derive MAC address from UID (same algorithm as firmware mac_from_uid())
  3. Display MAC in label format and TFTP filename
  4. Build firmware (make in Debug directory)
  5. Flash the firmware ELF/HEX
  6. Optionally create the skeleton TFTP config file on the server

Usage:
  python flash_and_label.py
  python flash_and_label.py --no-build       # skip build, flash existing ELF
  python flash_and_label.py --no-flash       # UID + label only (implies --no-build)
  python flash_and_label.py --create-config  # also write /srv/tftp/<MAC>.cfg skeleton
"""

import subprocess
import re
import sys
import argparse
import os
import glob

# -----------------------------------------------------------------------
# Configuration — adjust paths for your environment
# -----------------------------------------------------------------------
PROGRAMMER = (
    r"C:\Program Files\STMicroelectronics\STM32Cube"
    r"\STM32CubeProgrammer\bin\STM32_Programmer_CLI.exe"
)

FIRMWARE_ELF = (
    r"ModbusMasterWithEthernet\Debug\ModbusMasterWithEthernet.elf"
)

# STM32CubeIDE root — adjust if installed elsewhere
CUBIDE_ROOT = r"C:\ST\STM32CubeIDE_1.11.0\STM32CubeIDE"

MAKE = "make"
BUILD_DIR = r"ModbusMasterWithEthernet\Debug"

# Remote TFTP directory (only used with --create-config via pscp/Pageant)
TFTP_DIR = "/iotedgestorage/iot.tftp"
TFTP_SERVER = "pi@192.0.2.10"   # SSH target for --create-config

# pscp from PuTTY — uses Pageant for auth (Windows OpenSSH scp does not)
PSCP = r"C:\Program Files\PuTTY\pscp.exe"

STM32_UID_ADDR = 0x1FFFF7AC
# -----------------------------------------------------------------------


def read_uid_words():
    """Read 3 × 32-bit UID words from STM32 via SWD."""
    cmd = [
        PROGRAMMER,
        "-c", "port=SWD", "mode=UR", "freq=4000",
        "-r32", f"0x{STM32_UID_ADDR:08X}", "12",  # 12 bytes = 3 × 32-bit words
    ]
    try:
        result = subprocess.run(cmd, capture_output=True, text=True, timeout=30)
    except FileNotFoundError:
        sys.exit(f"ERROR: Programmer not found at:\n  {PROGRAMMER}")
    except subprocess.TimeoutExpired:
        sys.exit("ERROR: Programmer timed out — is the device connected?")

    output = result.stdout + result.stderr

    # STM32CubeProgrammer prints all words on one line, values WITHOUT 0x prefix:
    #   0x1FFFF7AC : 002A0019 4E585301 20353033
    for line in output.splitlines():
        if '1FFFF7AC' not in line.upper() or ':' not in line:
            continue
        after_colon = line.split(':', 1)[1].strip()
        data = [int(p, 16) for p in after_colon.split()
                if re.match(r'^[0-9A-Fa-f]{8}$', p)]
        if len(data) >= 2:
            return data[0], data[1], (data[2] if len(data) >= 3 else 0)

    sys.exit(
        "ERROR: Could not parse UID from programmer output.\n"
        "Raw output:\n" + output
    )


def find_toolchain_bin():
    """Return the bin/ directory of the newest gnu-tools-for-stm32 plugin."""
    pattern = os.path.join(
        CUBIDE_ROOT, "plugins",
        "com.st.stm32cube.ide.mcu.externaltools.gnu-tools-for-stm32.*",
        "tools", "bin",
    )
    candidates = sorted(glob.glob(pattern))   # sort → newest last
    if not candidates:
        sys.exit(
            f"ERROR: arm-none-eabi-gcc not found under {CUBIDE_ROOT}.\n"
            f"Set CUBIDE_ROOT in the script to your STM32CubeIDE installation."
        )
    return candidates[-1]   # newest version


def build_firmware(clean_first=False):
    """Run make in the Debug directory with the STM32CubeIDE toolchain on PATH."""
    build_dir = os.path.join(os.path.dirname(os.path.abspath(__file__)), BUILD_DIR)
    if not os.path.isdir(build_dir):
        sys.exit(f"ERROR: Build directory not found: {build_dir}")

    toolchain_bin = find_toolchain_bin()
    print(f"\nToolchain : {toolchain_bin}")
    print(f"Building  : {build_dir}")

    env = os.environ.copy()
    env["PATH"] = toolchain_bin + os.pathsep + env.get("PATH", "")

    if clean_first:
        print("Cleaning...")
        result = subprocess.run([MAKE, "clean"], cwd=build_dir, env=env)
        if result.returncode != 0:
            sys.exit("ERROR: make clean failed.")

    result = subprocess.run(
        [MAKE, "-j4", "all"],
        cwd=build_dir,
        env=env,
    )
    if result.returncode != 0:
        sys.exit("ERROR: Build failed — fix compiler errors before flashing.")
    print("Build successful.")


def uid_to_mac(uid0, uid1):
    """Derive 6-byte MAC from STM32 UID — must match firmware mac_from_uid()."""
    return [
        0x02,                       # locally administered, unicast
        (uid0 >>  0) & 0xFF,
        (uid0 >>  8) & 0xFF,
        (uid0 >> 16) & 0xFF,
        (uid0 >> 24) & 0xFF,
        (uid1 >>  0) & 0xFF,
    ]


def flash_firmware(elf_path):
    """Flash ELF to device and verify."""
    if not os.path.isfile(elf_path):
        sys.exit(f"ERROR: Firmware not found: {elf_path}")

    cmd = [
        PROGRAMMER,
        "-c", "port=SWD", "mode=UR", "freq=4000",
        "-w", elf_path,
        "-v",       # verify after write
        "-rst",     # reset after flash
    ]
    print("\nFlashing firmware...")
    result = subprocess.run(cmd, text=True)
    if result.returncode != 0:
        sys.exit("ERROR: Flashing failed.")
    print("Firmware flashed and verified.")


def create_config_skeleton(mac_str, tftp_server, tftp_dir):
    """SCP a skeleton config file to the TFTP server."""
    filename = f"{mac_str}.cfg"
    content = (
        f"# Config for device {mac_str}\n"
        f"mqtt_broker=192.0.2.10\n"
        f"mqtt_port=1883\n"
        f"mqtt_topic_prefix=modbus/{mac_str.replace('-','').lower()}\n"
        f"# slave=id,function,start_reg,count\n"
        f"# slave=1,3,0,5\n"
    )
    tmp = f"{filename}"
    with open(tmp, "w") as f:
        f.write(content)

    if not os.path.isfile(PSCP):
        print(f"WARNING: pscp not found at {PSCP} — upload {filename} manually to {tftp_dir}/")
        os.remove(tmp)
        return

    # -batch: non-interactive (no prompts); Pageant provides the key
    result = subprocess.run(
        [PSCP, "-batch", tmp, f"{tftp_server}:{tftp_dir}/{filename}"],
        text=True
    )
    os.remove(tmp)
    if result.returncode == 0:
        print(f"Config skeleton uploaded: {tftp_dir}/{filename}")
    else:
        print(f"WARNING: pscp failed — upload {filename} manually to {tftp_dir}/")


def print_label(mac):
    mac_dash   = "-".join(f"{b:02X}" for b in mac)
    mac_colon  = ":".join(f"{b:02X}" for b in mac)
    cfg_file   = f"{mac_dash}.cfg"

    border = "=" * 44
    print(f"\n{border}")
    print(f"  DEVICE LABEL")
    print(f"  MAC : {mac_colon}")
    print(f"  CFG : {cfg_file}")
    print(f"{border}\n")
    return mac_dash


def main():
    parser = argparse.ArgumentParser(description="Flash USR-DR302 and print MAC label")
    parser.add_argument("--no-build",      action="store_true", help="Skip build, flash existing ELF")
    parser.add_argument("--no-flash",      action="store_true", help="Skip build and flash (UID + label only)")
    parser.add_argument("--build-only",      action="store_true", help="Build firmware only, skip UID read and flash")
    parser.add_argument("--clean-and-build", action="store_true", help="Clean build artifacts then build, skip UID read and flash")
    parser.add_argument("--create-config",   action="store_true", help="SCP skeleton config to TFTP server")
    args = parser.parse_args()

    if args.build_only:
        build_firmware()
        print("Done.")
        return

    if args.clean_and_build:
        build_firmware(clean_first=True)
        print("Done.")
        return

    print("Reading STM32 UID...")
    uid0, uid1, uid2 = read_uid_words()
    print(f"UID: {uid0:08X} {uid1:08X} {uid2:08X}")

    mac = uid_to_mac(uid0, uid1)
    mac_str = print_label(mac)

    if not args.no_flash:
        if not args.no_build:
            build_firmware()
        elf = os.path.join(os.path.dirname(__file__), FIRMWARE_ELF)
        flash_firmware(elf)

    if args.create_config:
        create_config_skeleton(mac_str, TFTP_SERVER, TFTP_DIR)

    print("Done.")


if __name__ == "__main__":
    main()
