# Lifecycle safety and XLibre hotplug incident

## Permanent invariant

**Never load or unload `vkms` while an X server, including XLibre, is running.**
VKMS must be loaded during boot before LightDM starts XLibre. USB display
start/stop operations manage only the sender, receiver, and ADB reverse tunnel;
they must not invoke `modprobe`/`rmmod`, restart LightDM or XLibre, terminate
XFCE, or change the physical monitor.

## Known hotplug crash

- **2026-12-24 03:04:25:** `sudo modprobe vkms` was run while XLibre was
  already running. The previous X server logged `Segmentation fault at address
  0x0`, `Caught signal 11 (Segmentation fault). Server aborting`, and exited.
  LightDM then started a new X server and a new XFCE session.
- This is the known XLibre hotplug trigger. Do not reproduce it by loading or
  unloading VKMS under a running X server.
- The unrelated **02:41 machine reboot** is a separate unresolved incident. It
  is not investigated or explained by this document.

## Boot-time module loading

`/etc/modules-load.d/usb-display.conf` contains:

```text
vkms
```

The file was created without loading the module. Static systemd unit metadata
shows `systemd-modules-load.service` is `Before=sysinit.target`, while
`lightdm.service` requires and is ordered after `sysinit.target`. Thus the
module-loading service is ordered before LightDM. No reboot was performed, so
actual post-reboot module presence remains to be verified after the user's
manual reboot.

## Read-only preflight

Build and run:

```sh
make -C tools preflight
./tools/preflight
```

The check reads `/proc/modules` and queries RandR. It verifies that VKMS is
loaded, `Virtual-1-1` and `eDP-1` are available, and the VKMS sink provider is
associated with the Intel source provider. It never invokes `modprobe` and
never changes the display. `frame_sender` calls the same check before capture
or transmission; a failed check closes its listening socket and exits nonzero.

Current-host test (VKMS is not loaded):

```text
preflight: ERROR: VKMS is not loaded (/proc/modules has no vkms entry).
preflight: Stop; VKMS must be loaded before XLibre starts. This check never invokes modprobe.
exit_status=1
```

The test left VKMS unloaded, `eDP-1` active at 3240x2160, and the existing
RandR providers unchanged. Live streaming was not attempted.
