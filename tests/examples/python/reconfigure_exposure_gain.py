#!/usr/bin/env python3
"""Live reconfiguration of exposure time and gain in Python (PyGObject).

Demonstrates:
  - Opening the `cam` child proxy on `pylonsrc`
  - Detecting camera feature names across Basler Gen2 / Gen1 / CamEmu
    (ExposureTime vs ExposureTimeAbs vs ExposureTimeRaw, Gain vs GainRaw)
  - Switching from Auto Gain / Auto Exposure ("Continuous") to Manual ("Off")
    before writing manual values while the pipeline is PLAYING
  - Stepping manual exposure and gain live, then restoring Auto mode

Usage:
  python3 tests/examples/python/reconfigure_exposure_gain.py            # CamEmu
  python3 tests/examples/python/reconfigure_exposure_gain.py --serial <SN>
  python3 tests/examples/python/reconfigure_exposure_gain.py --serial <SN> --display
"""

import argparse
import os
import sys

import gi

gi.require_version("Gst", "1.0")
from gi.repository import GLib, Gst  # noqa: E402


def pick_property(obj, candidates):
    """Return the first property name that exists on `obj`, or None."""
    for name in candidates:
        if obj.find_property(name) is not None:
            return name
    return None


def set_enum(obj, prop_name: str, value_name: str) -> bool:
    """Set a dynamically registered GenICam enum property by symbolic name."""
    pspec = obj.find_property(prop_name)
    if pspec is None:
        return False
    obj.set_property(prop_name, value_name)
    return True


def set_numeric_clamped(obj, prop_name: str, value: float):
    """Set an int64 or float property clamped to its GParamSpec bounds."""
    pspec = obj.find_property(prop_name)
    if pspec is None:
        return None
    clamped = max(pspec.minimum, min(pspec.maximum, value))
    if isinstance(pspec.default_value, int):
        clamped = int(round(clamped))
    obj.set_property(prop_name, clamped)
    return obj.get_property(prop_name)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--serial", help="Camera serial number (omit to use CamEmu)")
    parser.add_argument(
        "--display",
        action="store_true",
        help="Show live video via autovideosink instead of fakesink",
    )
    args = parser.parse_args()

    if not args.serial:
        os.environ.setdefault("PYLON_CAMEMU", "1")
        os.environ.setdefault("PYLONSRC_SKIP_TRANSPORT_LAYERS", "usb,gige,cxp,cameralink")
        src_desc = (
            "pylonsrc name=src device-serial-number=0815-0000 "
            "! video/x-raw,format=GRAY8,width=640,height=480"
        )
    else:
        src_desc = f"pylonsrc name=src device-serial-number={args.serial}"

    sink_desc = "videoconvert ! autovideosink" if args.display else "fakesink"

    Gst.init(None)
    pipeline = Gst.parse_launch(f"{src_desc} ! {sink_desc}")
    src = pipeline.get_by_name("src")

    if pipeline.set_state(Gst.State.PLAYING) == Gst.StateChangeReturn.FAILURE:
        print("Failed to start pipeline", file=sys.stderr)
        pipeline.set_state(Gst.State.NULL)
        return 1

    # Access the dynamic GenICam camera child object
    cam = src.get_child_by_name("cam")
    exposure_prop = pick_property(cam, ("ExposureTime", "ExposureTimeAbs", "ExposureTimeRaw"))
    gain_prop = pick_property(cam, ("Gain", "GainRaw"))
    print(f"Camera: {cam.get_property('DeviceModelName')}")
    print(f"Detected properties: exposure={exposure_prop}, gain={gain_prop}")

    loop = GLib.MainLoop()
    step = {"index": 0}

    def on_step():
        i = step["index"]
        if i == 0:
            print("[step 0] Enabling Auto Gain & Auto Exposure (if supported)")
            set_enum(cam, "GainAuto", "Continuous")
            set_enum(cam, "ExposureAuto", "Continuous")
        elif i == 1:
            # Always disable Auto mode BEFORE writing manual Gain / ExposureTime.
            print("[step 1] Switching Auto -> Manual: low exposure & gain")
            set_enum(cam, "GainAuto", "Off")
            set_enum(cam, "ExposureAuto", "Off")
            if exposure_prop:
                val = set_numeric_clamped(cam, exposure_prop, 2000.0)
                print(f"  {exposure_prop} = {val}")
            if gain_prop:
                val = set_numeric_clamped(cam, gain_prop, 2.0)
                print(f"  {gain_prop} = {val}")
        elif i == 2:
            print("[step 2] Manual reconfiguration: higher exposure & gain")
            if exposure_prop:
                val = set_numeric_clamped(cam, exposure_prop, 15000.0)
                print(f"  {exposure_prop} = {val}")
            if gain_prop:
                val = set_numeric_clamped(cam, gain_prop, 10.0)
                print(f"  {gain_prop} = {val}")
        elif i == 3:
            print("[step 3] Restoring Auto Gain & Auto Exposure (if supported)")
            set_enum(cam, "GainAuto", "Continuous")
            set_enum(cam, "ExposureAuto", "Continuous")
        else:
            print("Done.")
            loop.quit()
            return GLib.SOURCE_REMOVE

        step["index"] += 1
        return GLib.SOURCE_CONTINUE

    bus = pipeline.get_bus()
    bus.add_signal_watch()

    def on_message(_bus, msg):
        if msg.type == Gst.MessageType.ERROR:
            err, dbg = msg.parse_error()
            print(f"ERROR: {err} ({dbg})", file=sys.stderr)
            loop.quit()

    bus.connect("message", on_message)
    GLib.timeout_add(500, on_step)

    try:
        loop.run()
    except KeyboardInterrupt:
        pass
    finally:
        pipeline.set_state(Gst.State.NULL)

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
