#!/usr/bin/env python3
"""Zero-copy, copy-pool, and high-FPS throughput/CPU benchmark for pylonsrc.

Cloud-runnable with Basler CamEmu by default, or against a physical camera via
`--serial <SN>`. Optionally runs Intel VTune hardware-sampling hotspots via
`--vtune`.

Examples:
  GST_PLUGIN_PATH_1_0=build/ext/pylon python3 tests/compat/bench_zerocopy.py
  GST_PLUGIN_PATH_1_0=build/ext/pylon python3 tests/compat/bench_zerocopy.py --vtune
  GST_PLUGIN_PATH_1_0=build/ext/pylon python3 tests/compat/bench_zerocopy.py --serial 21234567
"""

import argparse
import json
import os
import resource
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

DEFAULT_VTUNE = "/opt/intel/oneapi/vtune/latest/bin64/vtune"


def run_scenario_in_process(
    *,
    scenario: str,
    serial: str | None,
    width: int,
    height: int,
    fmt: str,
    frames: int,
    max_num_buffer: int,
    hold_frames: int,
    timeout_sec: int,
) -> dict:
    import gi

    gi.require_version("Gst", "1.0")
    from gi.repository import Gst

    Gst.init(None)

    dev_prop = f"device-serial-number={serial}" if serial else "device-index=0"
    if serial:
        caps = f"video/x-raw,format={fmt}"
        rate_prop = ""
    else:
        caps = f"video/x-raw,format={fmt},width={width},height={height}"
        rate_prop = " cam::ExposureTimeAbs=100 cam::AcquisitionFrameRateEnable=false"

    pipe_desc = (
        f"pylonsrc name=src {dev_prop}{rate_prop} stream::MaxNumBuffer={max_num_buffer} "
        f"! {caps} "
        f"! appsink name=sink emit-signals=false sync=false max-buffers={max(4, hold_frames + 2)}"
    )
    pipeline = Gst.parse_launch(pipe_desc)
    appsink = pipeline.get_by_name("sink")

    # Warm up pipeline into PLAYING and pull 2 frames before starting timers so
    # camera open / schema introspection are excluded from steady-state numbers.
    ret = pipeline.set_state(Gst.State.PLAYING)
    if ret == Gst.StateChangeReturn.FAILURE:
        pipeline.set_state(Gst.State.NULL)
        raise RuntimeError(f"Failed to start pipeline for scenario '{scenario}': {pipe_desc}")

    timeout_ns = timeout_sec * Gst.SECOND
    held = []
    warmup_count = max(2, hold_frames)
    frame_bytes = 0
    for _ in range(warmup_count):
        sample = appsink.emit("try-pull-sample", timeout_ns)
        if sample is None:
            pipeline.set_state(Gst.State.NULL)
            raise RuntimeError(f"Timed out during warmup for scenario '{scenario}'")
        if frame_bytes == 0:
            frame_bytes = sample.get_buffer().get_size()
        if len(held) < hold_frames:
            held.append(sample)

    r0 = resource.getrusage(resource.RUSAGE_SELF)
    t0 = time.perf_counter()

    pulled = 0
    for _ in range(frames):
        sample = appsink.emit("try-pull-sample", timeout_ns)
        if sample is None:
            break
        pulled += 1

    t1 = time.perf_counter()
    r1 = resource.getrusage(resource.RUSAGE_SELF)

    held.clear()
    pipeline.set_state(Gst.State.NULL)

    if pulled != frames:
        raise RuntimeError(f"Scenario '{scenario}' pulled {pulled}/{frames} frames")

    wall_s = max(t1 - t0, 1e-9)
    user_s = r1.ru_utime - r0.ru_utime
    sys_s = r1.ru_stime - r0.ru_stime
    cpu_s = user_s + sys_s
    total_mib = (frame_bytes * pulled) / (1024.0 * 1024.0)
    return {
        "scenario": scenario,
        "frames": pulled,
        "frame_bytes": frame_bytes,
        "total_mib": round(total_mib, 2),
        "wall_s": round(wall_s, 4),
        "cpu_s": round(cpu_s, 4),
        "user_s": round(user_s, 4),
        "sys_s": round(sys_s, 4),
        "fps": round(pulled / wall_s, 1),
        "mib_per_s": round(total_mib / wall_s, 1),
        "cpu_us_per_frame": round((cpu_s * 1e6) / pulled, 2),
    }


def make_env(args: argparse.Namespace) -> dict:
    env = os.environ.copy()
    if args.plugin_dir:
        prev = env.get("GST_PLUGIN_PATH_1_0", "")
        env["GST_PLUGIN_PATH_1_0"] = f"{args.plugin_dir}:{prev}" if prev else args.plugin_dir
    if args.serial:
        env["PYLON_CAMEMU"] = "0"
        env["PYLONSRC_SKIP_TRANSPORT_LAYERS"] = ""
    else:
        env.setdefault("PYLON_CAMEMU", "1")
        env.setdefault("PYLONSRC_SKIP_TRANSPORT_LAYERS", "usb,gige,cxp,cameralink")
    return env


def run_worker(args: argparse.Namespace, spec: dict, use_vtune: bool = False) -> dict:
    env = make_env(args)
    cmd = [
        sys.executable,
        str(Path(__file__).resolve()),
        "--worker",
        "--scenario",
        spec["name"],
        "--width",
        str(spec["width"]),
        "--height",
        str(spec["height"]),
        "--format",
        spec["format"],
        "--frames",
        str(spec["frames"]),
        "--max-num-buffer",
        str(spec["max_num_buffer"]),
        "--hold-frames",
        str(spec["hold_frames"]),
    ]
    if args.serial:
        cmd += ["--serial", args.serial]
    if args.plugin_dir:
        cmd += ["--plugin-dir", args.plugin_dir]

    if not use_vtune:
        proc = subprocess.run(cmd, env=env, capture_output=True, text=True, check=False)
        if proc.returncode != 0:
            raise RuntimeError(
                f"Worker failed for '{spec['name']}' (rc={proc.returncode}):\n"
                f"STDOUT: {proc.stdout}\nSTDERR: {proc.stderr}"
            )
        for line in reversed(proc.stdout.splitlines()):
            if line.startswith("BENCH_JSON:"):
                return json.loads(line[len("BENCH_JSON:"):])
        raise RuntimeError(f"Missing BENCH_JSON output for '{spec['name']}':\n{proc.stdout}")

    vtune = args.vtune_bin
    if not Path(vtune).exists() and shutil.which(vtune) is None:
        raise RuntimeError(f"VTune binary not found: {vtune}")

    with tempfile.TemporaryDirectory(prefix=f"vtune_{spec['name']}_") as tmpdir:
        res_dir = Path(tmpdir) / "r000hs"
        vt_cmd = [
            vtune,
            "-collect",
            "hotspots",
            "-knob",
            "sampling-mode=hw",
            "-result-dir",
            str(res_dir),
            "--",
            *cmd,
        ]
        proc = subprocess.run(vt_cmd, env=env, capture_output=True, text=True, check=False)
        if proc.returncode != 0:
            raise RuntimeError(
                f"VTune collection failed for '{spec['name']}' (rc={proc.returncode}):\n"
                f"{proc.stderr}"
            )
        result = None
        for line in reversed(proc.stdout.splitlines()):
            if line.startswith("BENCH_JSON:"):
                result = json.loads(line[len("BENCH_JSON:"):])
                break
        if result is None:
            result = {"scenario": spec["name"]}

        hotspots = subprocess.run(
            [
                vtune,
                "-report",
                "hotspots",
                "-r",
                str(res_dir),
                "-group-by",
                "module,function",
                "-limit",
                "10",
            ],
            capture_output=True,
            text=True,
            check=False,
        )
        result["vtune_hotspots"] = hotspots.stdout.strip()
        return result


def build_scenarios(args: argparse.Namespace) -> list[dict]:
    if args.serial:
        return [
            {
                "name": "hw_zerocopy",
                "width": 0,
                "height": 0,
                "format": "GRAY8",
                "frames": args.large_frames,
                "max_num_buffer": 10,
                "hold_frames": 0,
            },
            {
                "name": "hw_starvation_copy",
                "width": 0,
                "height": 0,
                "format": "GRAY8",
                "frames": args.large_frames,
                "max_num_buffer": 5,
                "hold_frames": 4,
            },
        ]
    return [
        {
            "name": "4k_rgb_zerocopy",
            "width": 4096,
            "height": 4096,
            "format": "RGB",
            "frames": args.large_frames,
            "max_num_buffer": 10,
            "hold_frames": 0,
        },
        {
            "name": "4k_rgb_starvation_copy",
            "width": 4096,
            "height": 4096,
            "format": "RGB",
            "frames": args.large_frames,
            "max_num_buffer": 5,
            "hold_frames": 4,
        },
        {
            "name": "4k_gray16_zerocopy",
            "width": 4096,
            "height": 4096,
            "format": "GRAY16_LE",
            "frames": args.large_frames,
            "max_num_buffer": 10,
            "hold_frames": 0,
        },
        {
            "name": "hifps_128_gray8",
            "width": 128,
            "height": 128,
            "format": "GRAY8",
            "frames": args.hifps_frames,
            "max_num_buffer": 10,
            "hold_frames": 0,
        },
    ]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--serial", help="Real camera serial number (default: CamEmu)")
    parser.add_argument("--plugin-dir", help="Path to directory containing libgstpylon.so")
    parser.add_argument("--large-frames", type=int, default=120, help="Frames for 4K/HW scenarios")
    parser.add_argument("--hifps-frames", type=int, default=5000, help="Frames for 128x128 hi-FPS")
    parser.add_argument("--only", help="Run only scenario with this name")
    parser.add_argument("--vtune", action="store_true", help="Collect Intel VTune HW hotspots")
    parser.add_argument("--vtune-bin", default=DEFAULT_VTUNE, help="Path to vtune binary")
    parser.add_argument("--json", action="store_true", help="Emit JSON output")
    # Internal worker arguments
    parser.add_argument("--worker", action="store_true", help=argparse.SUPPRESS)
    parser.add_argument("--scenario", default="", help=argparse.SUPPRESS)
    parser.add_argument("--width", type=int, default=4096, help=argparse.SUPPRESS)
    parser.add_argument("--height", type=int, default=4096, help=argparse.SUPPRESS)
    parser.add_argument("--format", default="RGB", help=argparse.SUPPRESS)
    parser.add_argument("--frames", type=int, default=100, help=argparse.SUPPRESS)
    parser.add_argument("--max-num-buffer", type=int, default=10, help=argparse.SUPPRESS)
    parser.add_argument("--hold-frames", type=int, default=0, help=argparse.SUPPRESS)
    args = parser.parse_args()

    if args.worker:
        res = run_scenario_in_process(
            scenario=args.scenario,
            serial=args.serial,
            width=args.width,
            height=args.height,
            fmt=args.format,
            frames=args.frames,
            max_num_buffer=args.max_num_buffer,
            hold_frames=args.hold_frames,
            timeout_sec=30,
        )
        print("BENCH_JSON:" + json.dumps(res), flush=True)
        return 0

    scenarios = build_scenarios(args)
    if args.only:
        scenarios = [s for s in scenarios if s["name"] == args.only]
        if not scenarios:
            print(f"Unknown scenario: {args.only}", file=sys.stderr)
            return 2

    results = []
    for spec in scenarios:
        results.append(run_worker(args, spec, use_vtune=args.vtune))

    if args.json:
        print(json.dumps(results, indent=2))
        return 0

    print(
        f"{'Scenario':<24} {'Frames':>7} {'Wall(s)':>8} {'CPU(s)':>8} "
        f"{'FPS':>8} {'MiB/s':>9} {'CPU us/f':>9}"
    )
    print("-" * 80)
    for r in results:
        print(
            f"{r['scenario']:<24} {r['frames']:>7} {r['wall_s']:>8.3f} "
            f"{r['cpu_s']:>8.3f} {r['fps']:>8.1f} {r['mib_per_s']:>9.1f} "
            f"{r['cpu_us_per_frame']:>9.2f}"
        )
        if "vtune_hotspots" in r:
            print("\n--- VTune Top Hotspots (" + r["scenario"] + ") ---")
            print(r["vtune_hotspots"])
            print()

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
