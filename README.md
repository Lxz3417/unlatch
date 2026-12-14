# unlatch

Small C program that resets a wireless mouse dongle when the forward side
button gets stuck in the pressed state.

## Background

I use a Rexus RX106 with its 2.4 GHz dongle (YICHIP 3151:3020) on KDE Plasma
Wayland. Every so often, clicking the forward side button leaves the kernel
thinking `BTN_EXTRA` is still held down. The mouse keeps moving and clicking
works, but pointer focus freezes: windows don't get focused when you click
them until you unplug and replug the dongle or suspend/resume.

Capturing the raw HID bytes showed the press report (0x10 for forward) arriving
while the release report never came. KWin blocks pointer focus updates while
any pointer button is pressed, so the stale state is enough to lock focus.

`unlatch` watches the mouse event node. If `BTN_EXTRA` stays down longer than a
normal click, it toggles the dongle's USB `authorized` flag (1 -> 0 -> 1). The
kernel removes and re-creates the input device, clearing the stuck button, and
everything works again after a short ~1 second blip.

## Install

Needs gcc and systemd.

```
make
sudo make install
```

That installs `/usr/local/bin/unlatch` and
`/etc/systemd/system/unlatch.service`, runs `systemctl daemon-reload`, and
enables + starts the service.

To remove it:

```
sudo make uninstall
```

Check that a reset works on your machine:

```
sudo unlatch --selftest
journalctl -u unlatch -n 20
```

## Configuration

Defaults work for the YICHIP 3151:3020 dongle with the device name
`YICHIP Wireless Device Mouse`. To change them, add a systemd drop-in
(`systemctl edit unlatch`):

```
[Service]
Environment=UNLATCH_THRESHOLD_MS=2000
Environment=UNLATCH_VID=3151
Environment=UNLATCH_PID=3020
Environment=UNLATCH_DEVNAME=YICHIP Wireless Device Mouse
```

`UNLATCH_THRESHOLD_MS` defaults to 1500. A normal click is around 200 ms, so
1500 gives plenty of margin before calling a press "stuck".

## Footprint

Idle numbers on Fedora 45 with systemd 262:

```
build            binary    RSS      PSS      cgroup
glibc (default)  19.6 KB   1.9 MB   138 KB   ~360 KB
musl static      65 KB     96 KB    80 KB    ~252 KB
```

The musl build is statically linked, so it has no shared libc or ld.so.cache
pages. It uses less memory but produces a bigger file. Build it with:

```
make MUSL=1
sudo make install
```

`musl-gcc` is in the distro package of the same name. The default gcc build
needs nothing beyond gcc and systemd.

One thread, zero context switches while idle: `poll()` has no timeout unless a
button is pressed, and the timeout is set to the remaining threshold instead of
a periodic tick. One journal line per incident.

## Good to know

- Holding the forward button on purpose for longer than the threshold will
  trigger a reset. There's no way to tell an intentional hold apart from a lost
  release from input state alone.
- Only `BTN_EXTRA` is watched. Left/right/middle are left alone because holding
  them (dragging, selecting) is normal.
- If the firmware keeps reporting the button as pressed after a reset, the
  program logs a note and waits for a release instead of looping resets.
- The service only writes sysfs for the configured VID:PID and runs with
  `ProtectSystem=strict`, `ProtectHome=yes`, `NoNewPrivileges=yes`, and other
  systemd hardening options.

## License

MIT
