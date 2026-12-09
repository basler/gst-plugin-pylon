// Copyright (C) 2026 Basler AG
//
// Example: Pulling frames via `appsink`, invoking GenICam commands via the
// `execute-command` action signal, and monitoring `pylonsrc-capture-error` /
// `pylonsrc-reconnect` bus messages in Rust.
//
// Usage:
//   cargo run --bin appsink_and_bus                 # Basler CamEmu
//   cargo run --bin appsink_and_bus -- <serial>     # Physical camera

use std::env;

use gstreamer as gst;
use gstreamer::prelude::*;
use gstreamer_app as gst_app;

fn main() -> Result<(), Box<dyn std::error::Error>> {
    let serial = env::args().nth(1);
    let desc = match serial {
        Some(sn) => format!(
            "pylonsrc name=src device-serial-number={sn} capture-error=skip \
             grab-timeout=2000 auto-reconnect=true \
             ! video/x-raw,format=GRAY8 \
             ! appsink name=sink emit-signals=false sync=false max-buffers=4"
        ),
        None => {
            env::set_var("PYLON_CAMEMU", "1");
            env::set_var("PYLONSRC_SKIP_TRANSPORT_LAYERS", "usb,gige,cxp,cameralink");
            "pylonsrc name=src device-serial-number=0815-0000 \
             ! video/x-raw,format=GRAY8,width=640,height=480 \
             ! appsink name=sink emit-signals=false sync=false max-buffers=4"
                .to_string()
        }
    };

    gst::init()?;

    let pipeline = gst::parse::launch(&desc)?.downcast::<gst::Pipeline>().unwrap();
    let src = pipeline.by_name("src").expect("pylonsrc element missing");
    let appsink = pipeline
        .by_name("sink")
        .expect("appsink element missing")
        .downcast::<gst_app::AppSink>()
        .unwrap();
    let bus = pipeline.bus().expect("pipeline has a bus");

    pipeline.set_state(gst::State::Playing)?;

    // Example of invoking a GenICam ICommand node via `execute-command`.
    // (For software triggers, configure TriggerMode/TriggerSource first and emit
    // "TriggerSoftware-FrameStart".)
    let _latched: bool = src.emit_by_name("execute-command", &[&"TimestampLatch"]);

    for i in 0..10 {
        while let Some(msg) = bus.pop() {
            match msg.view() {
                gst::MessageView::Element(el) => {
                    if let Some(st) = el.structure() {
                        if matches!(
                            st.name().as_str(),
                            "pylonsrc-capture-error" | "pylonsrc-reconnect"
                        ) {
                            println!("Bus event: {st}");
                        }
                    }
                }
                gst::MessageView::Error(err) => {
                    eprintln!("ERROR: {} ({:?})", err.error(), err.debug());
                    pipeline.set_state(gst::State::Null)?;
                    return Err(err.error().into());
                }
                _ => {}
            }
        }

        let sample = appsink
            .try_pull_sample(gst::ClockTime::from_seconds(5))
            .ok_or("Timed out waiting for sample")?;
        let buffer = sample.buffer().ok_or("Sample missing buffer")?;
        let map = buffer.map_readable()?;
        let first_byte = map.as_slice().first().copied().unwrap_or(0);
        println!(
            "Frame {i:2}: size={} bytes, pts={:?}, first_byte={first_byte}",
            map.len(),
            buffer.pts()
        );
    }

    pipeline.set_state(gst::State::Null)?;
    Ok(())
}
