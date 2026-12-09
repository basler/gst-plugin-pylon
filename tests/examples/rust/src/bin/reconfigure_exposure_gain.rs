// Copyright (C) 2026 Basler AG
//
// Example: Live reconfiguration of exposure time and gain in Rust using
// `gstreamer-rs`, including switching from Auto Gain / Auto Exposure
// ("Continuous") to Manual ("Off") while the pipeline is PLAYING.
//
// Usage:
//   cargo run --bin reconfigure_exposure_gain                 # Basler CamEmu
//   cargo run --bin reconfigure_exposure_gain -- <serial>     # Physical camera

use std::env;
use std::thread;
use std::time::Duration;

use gstreamer as gst;
use gstreamer::glib;
use gstreamer::prelude::*;

fn pick_property<'a>(obj: &glib::Object, candidates: &[&'a str]) -> Option<&'a str> {
    candidates
        .iter()
        .copied()
        .find(|name| obj.find_property(name).is_some())
}

/// Set a dynamically registered GenICam enum property by its symbolic name
/// (e.g. "Off", "Continuous") using `set_property_from_str`.
fn set_enum_by_name(obj: &glib::Object, prop_name: &str, value_name: &str) -> bool {
    if obj.find_property(prop_name).is_none() {
        return false;
    }
    obj.set_property_from_str(prop_name, value_name);
    true
}

/// Set a numeric GenICam property (f64 or i64) clamped to its GParamSpec bounds.
fn set_numeric_clamped(obj: &glib::Object, prop_name: &str, value: f64) -> Option<f64> {
    let pspec = obj.find_property(prop_name)?;

    if let Some(dspec) = pspec.downcast_ref::<glib::ParamSpecDouble>() {
        let clamped = value.clamp(dspec.minimum(), dspec.maximum());
        obj.set_property(prop_name, clamped);
        return Some(obj.property::<f64>(prop_name));
    }
    if let Some(ispec) = pspec.downcast_ref::<glib::ParamSpecInt64>() {
        let clamped = (value.round() as i64).clamp(ispec.minimum(), ispec.maximum());
        obj.set_property(prop_name, clamped);
        return Some(obj.property::<i64>(prop_name) as f64);
    }

    None
}

fn main() -> Result<(), Box<dyn std::error::Error>> {
    let serial = env::args().nth(1);
    let desc = match serial {
        Some(sn) => format!(
            "pylonsrc name=src device-serial-number={sn} capture-error=skip \
             grab-timeout=2000 ! fakesink"
        ),
        None => {
            env::set_var("PYLON_CAMEMU", "1");
            env::set_var("PYLONSRC_SKIP_TRANSPORT_LAYERS", "usb,gige,cxp,cameralink");
            "pylonsrc name=src device-serial-number=0815-0000 \
             ! video/x-raw,format=GRAY8,width=640,height=480 ! fakesink"
                .to_string()
        }
    };

    gst::init()?;

    let pipeline = gst::parse::launch(&desc)?.downcast::<gst::Pipeline>().unwrap();
    let src = pipeline.by_name("src").expect("pylonsrc element missing");

    pipeline.set_state(gst::State::Playing)?;

    // Access the dynamic GenICam camera child object via GstChildProxy.
    let child_proxy = src
        .clone()
        .dynamic_cast::<gst::ChildProxy>()
        .expect("pylonsrc implements GstChildProxy");
    let cam = child_proxy
        .child_by_name("cam")
        .expect("cam child proxy available after opening camera");

    let exposure_prop = pick_property(&cam, &["ExposureTime", "ExposureTimeAbs", "ExposureTimeRaw"]);
    let gain_prop = pick_property(&cam, &["Gain", "GainRaw"]);
    println!(
        "Camera: {} (exposure={:?}, gain={:?})",
        cam.property::<String>("DeviceModelName"),
        exposure_prop,
        gain_prop
    );

    println!("[step 0] Enabling Auto Gain & Auto Exposure (if supported)");
    set_enum_by_name(&cam, "GainAuto", "Continuous");
    set_enum_by_name(&cam, "ExposureAuto", "Continuous");
    thread::sleep(Duration::from_millis(500));

    // Always disable GainAuto / ExposureAuto ("Off") BEFORE writing manual values.
    println!("[step 1] Switching Auto -> Manual: low exposure & gain");
    set_enum_by_name(&cam, "GainAuto", "Off");
    set_enum_by_name(&cam, "ExposureAuto", "Off");
    if let Some(prop) = exposure_prop {
        if let Some(val) = set_numeric_clamped(&cam, prop, 2000.0) {
            println!("  {prop} = {val:.1}");
        }
    }
    if let Some(prop) = gain_prop {
        if let Some(val) = set_numeric_clamped(&cam, prop, 2.0) {
            println!("  {prop} = {val:.2}");
        }
    }
    thread::sleep(Duration::from_millis(500));

    println!("[step 2] Manual reconfiguration: higher exposure & gain");
    if let Some(prop) = exposure_prop {
        if let Some(val) = set_numeric_clamped(&cam, prop, 15000.0) {
            println!("  {prop} = {val:.1}");
        }
    }
    if let Some(prop) = gain_prop {
        if let Some(val) = set_numeric_clamped(&cam, prop, 10.0) {
            println!("  {prop} = {val:.2}");
        }
    }
    thread::sleep(Duration::from_millis(500));

    println!("[step 3] Restoring Auto Gain & Auto Exposure (if supported)");
    set_enum_by_name(&cam, "GainAuto", "Continuous");
    set_enum_by_name(&cam, "ExposureAuto", "Continuous");

    pipeline.set_state(gst::State::Null)?;
    println!("Done.");
    Ok(())
}
