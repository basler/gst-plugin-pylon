# v2.0.0 contributor feedback follow-up

Local fixes on `feature/v2.0.0` for the findings in
[issue #156](https://github.com/basler/gst-plugin-pylon/issues/156):

- **Partial / Viewer PFS and frame rate.** A PFS owns free-run negotiation
  only when it leaves `AcquisitionFrameRateEnable` on (or contains a rate-only
  line that the plugin activates like an explicit `cam::` write). A
  bit-depth-only PFS, or a Viewer export with Enable off, leaves caps in
  control: `framerate=20/1` programs 20 fps again. An activated limiter that
  disagrees with fixed caps fails negotiation and posts a first-class warning
  that names both rates and how to fix it.
- **Triggered capture.** Caps are nominal. Negotiation does not program the
  limiter from `framerate=60/1` or `0/1`.
- **Camera vs stream-grabber caches.** Distinct keys. Warm `gst-inspect`
  exposes `stream::MaxNumBuffer` / `MaxTransferSize` again.
- **Unwritable cache.** Warnings under `GST_DEBUG=pylonsrc:2` with path and
  errno; capture continues.

**Hardware sign-off remains open** on the Orin NX + ace 2 setup.
See [HARDWARE_SIGNOFF.md](HARDWARE_SIGNOFF.md#orin-nx-contributor-retest-issue-156).

## Draft reply to @poeggi

> Thanks again for the thorough Orin numbers and for pinning down the PFS /
> frame-rate interaction.
>
> **Is “any PFS ⇒ camera owns frame rate” intended?** No. That was a bug in
> the intermediate build you tested (`5715b7eb`). Ownership applies only when
> the acquisition limiter is **explicitly activated**: a
> `cam::AcquisitionFrameRate` write, or a PFS that leaves
> `AcquisitionFrameRateEnable` on (a rate-only PFS is treated like an
> explicit rate write). Your 12-bit-readout-only PFS, and a typical pylon
> Viewer export with `AcquisitionFrameRateEnable=0`, leave
> `framerate=20/1` in control. Caps program the limiter and the rate.
>
> **Which wins when caps and `cam::` / PFS disagree?** For ordinary free-run,
> use caps only—that is still the recommended path. When the limiter *is*
> activated, it participates in negotiation: a downstream range prefers the
> camera rate; **fixed caps that disagree fail negotiation** before any
> buffer, with a bus warning that names both rates and suggests matching
> caps, trimming the PFS, or clearing the enable switch. We will not keep
> streaming at 21.7 fps under caps that say `20/1`.
>
> **Are `cam::AcquisitionFrameRate` / `Enable` meant to be exposed?** Yes
> (PR #147 / hardware-trigger use). For free-run, prefer caps. For an
> external frame trigger, leave the limiter off and treat caps as nominal
> (`60/1` or `0/1`); set `cam::` only when you want a safety limit. A live
> `cam::` rate write renegotiates (ranges adopt it; fixed mismatch fails).
>
> Separately: camera and stream-grabber inspect caches no longer share a key,
> and an unwritable cache directory now warns under `GST_DEBUG=pylonsrc:2`.
>
> When you can, please retest the original 4K NVMM pipeline **without** the
> `cam::` frame-rate workaround (bit-depth PFS + `framerate=20/1`), confirm
> warm inspect still lists `stream::MaxTransferSize`, and—if you have the
> setup—try a slightly-above-60 Hz FrameStart with the limiter off and
> nominal `60/1` caps. Checklist:
> `tests/compat/HARDWARE_SIGNOFF.md` (Orin NX section).
