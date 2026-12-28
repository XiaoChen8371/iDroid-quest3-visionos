# Quest hand input

The host uses OpenXR joint data and FB aim, with EXT hand interaction actions on
runtimes advertising the profile. The hand action bindings are independent of Touch
trigger bindings. When available, the EXT data source request asks for optical
joints to avoid interpreting a controller grip as a pinch.

Reference samples (interface usage only)

- [Meta XrHandsAndControllers](https://github.com/meta-quest/Meta-OpenXR-SDK/tree/main/Samples/XrSamples/XrHandsAndControllers)
- [Meta XrHandsFB](https://github.com/meta-quest/Meta-OpenXR-SDK/tree/main/Samples/XrSamples/XrHandsFB)
- [Meta XrHandDataSource](https://github.com/meta-quest/Meta-OpenXR-SDK/tree/main/Samples/XrSamples/XrHandDataSource)

## Verification

Run from the repository root on a host with a C++20 compiler.

    c++ -std=c++20 -Wall -Wextra -Werror vr/tools/test_spatial_input.cpp -o /tmp/test_spatial_input
    /tmp/test_spatial_input

On a connected headset with the standalone app running, inspect the latest status.

    adb shell run-as dev.visiondroid.vr cat cache/xr-status.txt

- hand_profile indicates that EXT actions were attached. hand_actions, hands,
  aim and joint_fallback are live bit masks (1 right, 2 left, 3 both).
- source is the last selected device (1 right Touch, 2 left Touch, 3 hands,
  4 head reticle, 5 direct finger touch). A pointer value of -1,-1 means no current pointer.
- direct_hands is a live bit mask (1 right, 2 left, 3 both) for near-field
  direct finger touch, and direct_taps counts direct-touch releases.
- pinches counts rising edges. taps and drags count outgoing touch releases,
  not acknowledgments from the guest.
- With valid head tracking, look up and center the headset on the left
  (recenter) or middle (Home) target for 1.2 seconds, or the right (exit)
  target for two seconds. Moving off the target cancels the dwell. Holding A+B or X+Y for
  two seconds is an alternative. The reticle alone cannot click guest content.

Each hand must be visible and open for at least 25 ms before it can initiate
a new pinch. After losing tracking, open the hand over the panel before
pinching again. A second hand already pinched during a drag must also open
before it can take over.

Near-field direct finger touch probes each extended index fingertip against the
virtual arm's-reach touch plane (6DoF projection) or rendered surface (curved
cylinder / flat quad). Both hands can hover and tap concurrently on independent
multi-touch finger slots (right = finger 0, left = finger 1) for direct virtual
keyboard typing. Fingertips must approach through the front hover zone for at
least 20 ms before pressing and pull back past the release hysteresis threshold
to lift.

In far-field mode, the guest receives a single normalized contact identified by
the hand ray, with palm-driven lateral and vertical motion during a pinch.
Per-window 3D depth separation remains constrained by RealitySimulation's
single composited virtual display view.

The app samples a 160 by 80 pixel area around a hovering hand pointer at most
once per four render ticks. It only inspects the guest texture in memory.
A nearby isolated neutral bar can shift the hover point vertically by at most
11 pixels for 110 ms after sampling. On a captured handle, a drag release is
held at its final position for up to 140 ms to limit momentum. Another input
flushes the release. Normal scrolling and taps bypass this delay.
