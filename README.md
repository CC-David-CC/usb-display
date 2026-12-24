# usb-display

Local Phase 1 project for using a Samsung Galaxy S25 Ultra as an extended
Linux X11 display over USB.

This is a standalone local Git repository. It has no upstream remote.

## Host implementation

- VKMS virtual output `Virtual-1-1`, currently configured at 3120 x 1440
  immediately to the right of the 3240 x 2160 laptop display.
- MIT-SHM framebuffer capture with a persistent BGRA8888 framebuffer.
- Raw full-frame TCP transport through ADB reverse forwarding.
- Android receiver source and a local APK build script.

## Build the host tools

```sh
cd tools
make
```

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

VKMS remains loaded. No kernel module, XLibre restart, or shared-memory
permission changes are part of this repository setup.
