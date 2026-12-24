# usb-display

Local Phase 1 project for using a Samsung Galaxy S25 Ultra as an extended
Linux X11 display over USB.

This is a standalone local Git repository. It has no upstream remote.

## Host implementation

- VKMS virtual output `Virtual-1-1`, intended at 3120 x 1440 immediately
  to the right of the 3240 x 2160 laptop display.
- MIT-SHM framebuffer capture with a persistent BGRA8888 framebuffer.
- Raw full-frame TCP transport through ADB reverse forwarding.
- Android receiver source and a local APK build script.

## Build the host tools

```sh
cd tools
make
```

This builds the capture, sender, and read-only `preflight` check.

## Build the Android receiver

```sh
cd android
./build.sh
```

The build requires the Android SDK and build tools already installed on the
host. The APK and debug keystore are intentionally ignored by Git.

## Current verification status

The virtual monitor and independent MIT-SHM capture have been verified. Raw
ADB reverse transport has been tested. Live Android frame delivery is still
being verified; see `results/` for the captured measurements and logs.

## Lifecycle safety and preflight

VKMS is configured to load at boot through `/etc/modules-load.d/usb-display.conf`.
**Never load or unload VKMS while XLibre is running.** See
`docs/lifecycle-safety.md` for the known hotplug crash and the separate
unresolved 02:41 reboot incident.

Run `./tools/preflight` before activation or streaming. It is read-only, never
invokes `modprobe`, and exits nonzero with a diagnostic if VKMS, the virtual
output, or the required provider association is missing. The sender also runs
this check before capture or transmission. The current host has VKMS unloaded,
so the preflight correctly stops with exit status 1; live streaming was not
attempted.
