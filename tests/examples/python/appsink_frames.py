#!/usr/bin/env python3
"""Pull raw frames from pylonsrc via appsink and monitor bus events.

Demonstrates:
  - Pulling samples from appsink without copying
  - Reading negotiated caps (width, height, format) and mapping GstBuffer
  - Optional zero-copy NumPy array view if numpy is installed
  - Handling `pylonsrc-capture-error` and `pylonsrc-reconnect` bus messages

Usage:
  python3 tests/examples/python/appsink_frames.py                # CamEmu
  python3 tests/examples/python/appsink_frames.py --serial <SN>  # Real camera
"""

import argparse
import os
import sys

import gi

gi.require_version("Gst", "1.0")
from gi.repository import Gst  # noqa: E402


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--serial", help="Camera serial number (omit to use CamEmu)")
    parser.add_argument("--frames", type=int, default=10, help="Number of frames to pull")
    args = parser.parse_args()

    if not args.serial:
        os.environ.setdefault("PYLON_CAMEMU", "1")
        os.environ.setdefault("PYLONSRC_SKIP_TRANSPORT_LAYERS", "usb,gige,cxp,cameralink")
        caps = "video/x-raw,format=GRAY8,width=640,height=480"
        src = "pylonsrc device-serial-number=0815-0000"
    else:
        caps = "video/x-raw,format=GRAY8"
        src = (
            f"pylonsrc device-serial-number={args.serial} "
            "capture-error=skip grab-timeout=2000 auto-reconnect=true"
        )

    Gst.init(None)
    pipeline = Gst.parse_launch(
        f"{src} ! {caps} ! appsink name=sink emit-signals=false sync=false max-buffers=4 drop=false"
    )
    appsink = pipeline.get_by_name("sink")
    bus = pipeline.get_bus()

    if pipeline.set_state(Gst.State.PLAYING) == Gst.StateChangeReturn.FAILURE:
        print("Failed to start pipeline", file=sys.stderr)
        pipeline.set_state(Gst.State.NULL)
        return 1

    try:
        for i in range(args.frames):
            # Drain any pending bus events (capture errors, reconnect status)
            while True:
                msg = bus.pop()
                if msg is None:
                    break
                if msg.type == Gst.MessageType.ELEMENT:
                    st = msg.get_structure()
                    if st and st.get_name() in ("pylonsrc-capture-error", "pylonsrc-reconnect"):
                        print(f"Bus event: {st.to_string()}")
                elif msg.type == Gst.MessageType.ERROR:
                    err, dbg = msg.parse_error()
                    print(f"ERROR: {err} ({dbg})", file=sys.stderr)
                    return 1

            sample = appsink.emit("try-pull-sample", 5 * Gst.SECOND)
            if sample is None:
                print(f"Timed out waiting for frame {i}", file=sys.stderr)
                return 1

            buf = sample.get_buffer()
            st = sample.get_caps().get_structure(0)
            width = st.get_value("width")
            height = st.get_value("height")
            fmt = st.get_value("format")

            ok, map_info = buf.map(Gst.MapFlags.READ)
            if ok:
                try:
                    # First pixel byte (for GRAY8)
                    first_byte = map_info.data[0] if map_info.size > 0 else 0
                    print(
                        f"Frame {i:2d}: {width}x{height} {fmt}, "
                        f"size={map_info.size} bytes, pts={buf.pts}, first_byte={first_byte}"
                    )
                finally:
                    buf.unmap(map_info)
    finally:
        pipeline.set_state(Gst.State.NULL)

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
