#!/usr/bin/env python3
"""Software-triggered acquisition using the `execute-command` action signal.

Demonstrates:
  - Configuring `TriggerSource=Software` and `TriggerMode=On` on `cam`
  - Firing frames on demand with `pylonsrc.emit("execute-command", ...)`
  - Pulling each triggered frame synchronously from `appsink`

Usage:
  python3 tests/examples/python/software_trigger.py                # CamEmu
  python3 tests/examples/python/software_trigger.py --serial <SN>  # Real camera
"""

import argparse
import os
import sys
import time

import gi

gi.require_version("Gst", "1.0")
from gi.repository import Gst  # noqa: E402


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--serial", help="Camera serial number (omit to use CamEmu)")
    parser.add_argument("--frames", type=int, default=5, help="Number of triggered frames")
    args = parser.parse_args()

    if not args.serial:
        os.environ.setdefault("PYLON_CAMEMU", "1")
        os.environ.setdefault("PYLONSRC_SKIP_TRANSPORT_LAYERS", "usb,gige,cxp,cameralink")
        pipe_desc = (
            "pylonsrc name=src device-serial-number=0815-0000 grab-timeout=5000 "
            "! video/x-raw,format=GRAY8,width=640,height=480 "
            "! appsink name=sink emit-signals=false sync=false async=false"
        )
    else:
        pipe_desc = (
            f"pylonsrc name=src device-serial-number={args.serial} grab-timeout=5000 "
            "! appsink name=sink emit-signals=false sync=false async=false"
        )

    Gst.init(None)
    pipeline = Gst.parse_launch(pipe_desc)
    src = pipeline.get_by_name("src")
    appsink = pipeline.get_by_name("sink")

    # Configure software trigger before transitioning to PLAYING
    cam = src.get_child_by_name("cam")
    trigger_cmd = None
    if cam.get_property("DeviceModelName") == "Emulation":
        print("Basler CamEmu does not generate frames on software trigger; pulling free-run")
    elif cam.find_property("TriggerSource-FrameStart") is not None:
        cam.set_property("TriggerSource-FrameStart", "Software")
        cam.set_property("TriggerMode-FrameStart", "On")
        trigger_cmd = "TriggerSoftware-FrameStart"
        print("Configured FrameStart software trigger")
    elif cam.find_property("TriggerSource") is not None:
        cam.set_property("TriggerSource", "Software")
        cam.set_property("TriggerMode", "On")
        trigger_cmd = "TriggerSoftware"
        print("Configured software trigger")
    else:
        print("Camera does not expose Software trigger; pulling free-run")

    if (
        pipeline.set_state(Gst.State.PLAYING) == Gst.StateChangeReturn.FAILURE
        or pipeline.get_state(5 * Gst.SECOND)[0] == Gst.StateChangeReturn.FAILURE
    ):
        print("Failed to start pipeline", file=sys.stderr)
        pipeline.set_state(Gst.State.NULL)
        return 1

    # Wait until caps negotiation completes (= StartGrabbing() armed)
    src_pad = src.get_static_pad("src")
    for _ in range(200):
        if src_pad.get_current_caps() is not None:
            break
        time.sleep(0.01)

    try:
        for i in range(args.frames):
            if trigger_cmd is not None:
                ok = src.emit("execute-command", trigger_cmd)
                if not ok:
                    print(f"execute-command({trigger_cmd}) failed", file=sys.stderr)
                    return 1

            sample = appsink.emit("try-pull-sample", 5 * Gst.SECOND)
            if sample is None:
                print(f"Timed out waiting for triggered frame {i}", file=sys.stderr)
                return 1

            buf = sample.get_buffer()
            print(f"Triggered frame {i}: size={buf.get_size()} bytes, pts={buf.pts}")
    finally:
        pipeline.set_state(Gst.State.NULL)

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
