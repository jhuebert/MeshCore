#!/usr/bin/env python3
"""Install the one-time nRF52 OTA seed over USB serial DFU.

Usage:
    python3 nrf52_seed_install.py <Board>_repeater_ota-v<version>-seed.zip

The script finds the repeater's USB port, enters serial DFU with the
1200-baud touch, and runs adafruit-nrfutil. It creates a private Python
environment for pyserial and adafruit-nrfutil on first use, so no global
packages are needed.

A UF2 drag cannot be used for the first seed on a bootloader whose settings
page still describes an older image. Serial DFU updates that page.
"""

from __future__ import annotations

import argparse
import json
import os
import shutil
import subprocess
import sys
import time
import zipfile
from pathlib import Path

VENDOR_IDS = (0x239A, 0x2886)  # Adafruit and Seeed Studio
PRODUCT_HINTS = (
    "t1000",
    "xiao",
    "sensecap",
    "ht-n5262",
    "techo",
    "thinknode",
    "wio tracker",
    "rak",
)
VENV_MARKER = "MESHCORE_SEED_VENV"


def cache_dir() -> Path:
    if sys.platform == "win32":
        base = Path(os.environ.get("LOCALAPPDATA", Path.home() / "AppData" / "Local"))
    elif sys.platform == "darwin":
        base = Path.home() / "Library" / "Caches"
    else:
        base = Path(os.environ.get("XDG_CACHE_HOME", Path.home() / ".cache"))
    return base / "meshcore-seed"


def venv_python(venv: Path) -> Path:
    return venv / ("Scripts/python.exe" if sys.platform == "win32" else "bin/python")


def bootstrap() -> None:
    if os.environ.get(VENV_MARKER):
        return
    try:
        import serial  # noqa: F401
        import nordicsemi  # noqa: F401
        return
    except ImportError:
        pass

    venv = cache_dir() / "venv"
    python = venv_python(venv)
    if not python.exists():
        print("Setting up a private Python environment for the flasher.")
        print("This happens once and needs internet access.")
        try:
            import venv as venv_module

            venv.parent.mkdir(parents=True, exist_ok=True)
            venv_module.EnvBuilder(with_pip=True).create(venv)
        except Exception as exc:
            sys.exit(
                "Could not create a Python environment.\n"
                "Install Python 3 with venv and pip, then run this script again.\n"
                f"Details: {exc}"
            )
        subprocess.check_call(
            [
                str(python),
                "-m",
                "pip",
                "install",
                "--disable-pip-version-check",
                "-q",
                "pyserial==3.5",
                "adafruit-nrfutil==0.5.3.post16",
            ]
        )
    env = dict(os.environ)
    env[VENV_MARKER] = "1"
    os.execve(str(python), [str(python), str(Path(__file__).resolve()), *sys.argv[1:]], env)


def nrfutil_command() -> list[str]:
    exe = Path(sys.executable)
    names = ["adafruit-nrfutil.exe", "adafruit-nrfutil"] if sys.platform == "win32" else [
        "adafruit-nrfutil"
    ]
    for name in names:
        candidate = exe.parent / name
        if candidate.exists():
            return [str(candidate)]
    found = shutil.which("adafruit-nrfutil")
    if found:
        return [found]
    return [sys.executable, "-c", "from nordicsemi.__main__ import cli; cli()"]


def matching_ports() -> list:
    from serial.tools import list_ports

    ports = []
    for port in list_ports.comports():
        product = (port.product or "").lower()
        if port.vid in VENDOR_IDS or any(hint in product for hint in PRODUCT_HINTS):
            ports.append(port)
    return ports


def choose_port(explicit: str | None) -> str:
    if explicit:
        return explicit
    ports = matching_ports()
    if not ports:
        from serial.tools import list_ports

        visible = "\n".join(f"  {p.device}  {p.product or ''}" for p in list_ports.comports())
        sys.exit(
            "No repeater USB port found. Connect it with a data cable and try again.\n"
            "If the node is in UF2 BOOT mode, the port should still appear.\n"
            + ("Visible ports:\n" + visible if visible else "No serial ports are visible.")
            + "\nPass --port if the repeater is one of these."
        )
    if len(ports) > 1:
        lines = "\n".join(f"  {p.device}  {p.product or ''}" for p in ports)
        sys.exit(
            "More than one possible USB port found. Unplug the others or pass --port.\n" + lines
        )
    return ports[0].device


def port_access_hint(port: str) -> str | None:
    """Return a Linux-specific fix message when the port is not openable."""
    if not sys.platform.startswith("linux") or not os.path.exists(port):
        return None
    if os.access(port, os.R_OK | os.W_OK):
        return None
    group = None
    try:
        import grp

        group = grp.getgrgid(os.stat(port).st_gid).gr_name
    except (ImportError, KeyError, OSError):
        pass
    lines = [f"No permission to open {port}."]
    if group:
        lines.append(f"Add your user to the group that owns it: sudo usermod -aG {group} $USER")
    else:
        lines.append("Add your user to the group that owns the port.")
    lines.append("Then log out and back in, so the new group membership applies.")
    return "\n".join(lines)


def enter_serial_dfu(port: str) -> str:
    import serial

    hint = port_access_hint(port)
    if hint:
        sys.exit(hint)
    print(f"Requesting serial DFU on {port}.")
    try:
        with serial.Serial(port, 1200, timeout=0.2, write_timeout=0.5) as device:
            device.dtr = True
            time.sleep(0.2)
            try:
                device.dtr = False
            except OSError:
                # Closing the port drops DTR too; the touch still lands.
                pass
            time.sleep(0.2)
    except (OSError, serial.SerialException) as exc:
        print(f"Could not send the 1200-baud touch: {exc}")
        print("If the node is already in BOOT mode, flashing will still be attempted.")

    # The app disappears and a DFU port appears. If the node was already in
    # DFU, the same port may persist. Windows can take several seconds to
    # re-enumerate, so poll rather than assuming the port is ready.
    deadline = time.monotonic() + 10.0
    while time.monotonic() < deadline:
        ports = matching_ports()
        if ports:
            for candidate in ports:
                if candidate.device != port:
                    return candidate.device
            return ports[0].device
        time.sleep(0.5)
    sys.exit(
        "The repeater USB port did not come back after the DFU request.\n"
        "Unplug and reconnect it, then run this script again."
    )


def validate_package(path: Path) -> None:
    if path.suffix.lower() == ".uf2":
        sys.exit(
            "That is a UF2 drag file. Use the -seed.zip seed package with this script."
        )
    if not path.is_file():
        sys.exit(f"No such file: {path}")
    if not zipfile.is_zipfile(path):
        sys.exit("That is not a serial DFU package. Use the -seed.zip seed file.")
    with zipfile.ZipFile(path) as archive:
        if "manifest.json" not in archive.namelist():
            sys.exit("The zip has no manifest.json. Use the -seed.zip seed file.")
        manifest = json.loads(archive.read("manifest.json"))
    application = manifest.get("manifest", {}).get("application", {})
    if not application.get("bin_file") or not application.get("dat_file"):
        sys.exit("The zip is not an application DFU package. Use the -seed.zip seed file.")


def flash(package: Path, port: str) -> None:
    command = nrfutil_command() + [
        "dfu",
        "serial",
        "-p",
        port,
        "-b",
        "115200",
        "--singlebank",
        "-pkg",
        str(package),
    ]
    print(f"Writing {package.name} to {port}.")
    subprocess.check_call(command)


def wait_for_app(port: str, timeout: float = 30.0) -> None:
    """Give the node a moment, then print its version if the CLI answers."""
    import serial

    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        time.sleep(0.75)
        ports = matching_ports()
        if not ports:
            continue
        device = ports[0].device
        try:
            with serial.Serial(device, 115200, timeout=0.3, write_timeout=0.5) as link:
                link.write(b"ver\r")
                time.sleep(0.8)
                reply = link.read(512).decode(errors="replace").strip()
            if "  -> " in reply:
                print("Node is running:")
                print(reply)
                return
        except (OSError, serial.SerialException):
            pass
    print("Seed written. If the node does not answer, reconnect USB and run `ver` in a serial terminal.")


def find_package(explicit: str | None) -> Path:
    if explicit:
        return Path(explicit).expanduser()
    here = Path(__file__).resolve().parent
    for directory in (Path.cwd(), here):
        packages = sorted(directory.glob("*-seed.zip"))
        if len(packages) == 1:
            return packages[0]
        if len(packages) > 1:
            sys.exit(
                "More than one *-seed.zip in this folder. Pass the one you want:\n"
                + "\n".join(f"  {p.name}" for p in packages)
            )
    sys.exit(
        "Pass the seed package, for example:\n"
        "  python3 nrf52_seed_install.py t1000e_repeater_ota-v1.19.0-seed.zip"
    )


def main() -> None:
    parser = argparse.ArgumentParser(
        description="Install the one-time nRF52 OTA seed over USB serial DFU."
    )
    parser.add_argument("package", nargs="?", help="path to *-seed.zip")
    parser.add_argument("--port", help="USB serial port, if you want to choose it yourself")
    args = parser.parse_args()

    package = find_package(args.package)
    validate_package(package)
    bootstrap()
    port = choose_port(args.port)
    port = enter_serial_dfu(port)
    flash(package, port)
    wait_for_app(port)


if __name__ == "__main__":
    main()
