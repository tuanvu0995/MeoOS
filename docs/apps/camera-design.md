# Camera

Cameras in MeoOS: a kernel camera core, a small app interface, the Camera app and, later, a USB driver.

**Built:** the camera core, the two system calls and the requests on a camera descriptor, the SDK module
`meokit::camera`, the permission and the in-use sign, the Camera app, and a fake camera for test builds.
**Planned:** the USB video (UVC) driver. Until it exists, a normal image never has a camera: the Camera app
shows `No camera`.

## Scope

**Built**

- Live preview, by default YUY2 640 x 480 at 30 frames per second.
- Photo at the camera's best mode, saved as JPEG.
- Choose the camera and the size; **Mirror** (preview only).
- Thumbnail of the last photo, which opens it in Photos.
- Hot-plug: cameras appear and disappear while the app runs.
- Permission per app, and the in-use sign in the top bar that apps cannot hide.

**Later** (not designed here): video with sound, timer and burst, image controls (brightness, exposure, focus),
filters, camera access from the browser, sharing one camera between apps.

**Photos** are written to `<home>/Pictures/Camera/IMG_YYYYMMDD_HHMMSS.jpg` in local time; a further photo in the
same second gets `_2`, `_3`, ... While the wall clock is not set the name is `IMG_<n>.jpg` with the lowest free
number. The naming is in `capture_core::name` with host tests.

## Architecture

```mermaid
classDiagram
    class camera_source {
        <<interface>>
        modes()
        start(mode, sink)
        stop()
        release()
    }
    class core["camera core: kernel/camera.c"] {
        camera_register()
        camera_unregister()
        camera_fill_buffer()
        camera_frame_done()
        camera_open() / close()
        camera_start() / stop() / take()
    }
    class sys["system calls: proc/sys_cam.c"] {
        C3_cam_list
        C3_cam_open
        ioctl CAM_IOC_*
        maps buffers read-only
    }
    class sdk["meokit::camera"] {
        list()
        Camera
        Frame
    }
    class app["Camera app"]
    class fake["fake camera: kernel/camera_fake.c (CAMERA_FAKE=1)"]
    class uvc["UVC driver (Planned)"]
    camera_source <|.. fake
    camera_source <|.. uvc
    core --> camera_source : calls
    sys --> core
    sdk --> sys : system calls
    app --> sdk
    core ..> privacy : begin / end
    core ..> sandbox : sbx_on_change
    core ..> session : lock, log out
```

- **The kernel only moves bytes.** A frame reaches the app exactly as the camera sent it (YUY2 pixels or one
  JPEG image). Every decoder (`rust/c3pixel`) runs in the app's own process, where a malformed frame can only
  harm that app.
- **The core is device-independent.** It knows `struct camera_source`, not USB.
- The core never calls the display server; the in-use sign goes through `include/privacy.h`
  ([privacy-indicator.md](../ui/privacy-indicator.md)).

## Camera core

Interface: `sdk/include/camera.h`. At most 4 cameras (`CAM_MAX`), 32 modes each (`CAM_MODES_MAX`), 4 MB per frame
(`CAM_FRAME_MAX`; a mode with larger frames is not listed), one owner per camera. Camera ids are never reused.

**Sources.** A driver calls `camera_register(name, ops, dev)` from task context. `camera_unregister(id)` never
sleeps and calls nothing of the source, so it may be called from a detach callback that holds the driver's own
locks: the stream is marked closed at once, and the core's task then calls `stop()` and `release()`. A source's
`stop()` therefore has to work for a device that is already gone, and `dev` has to stay valid until
`release()`.

**Frame buffers.** A running stream has three buffers of the mode's largest frame, in whole pages: one the
source fills, one holding the newest complete frame, one the app holds. Completing and taking a frame exchange
indexes only, so no pixel is copied in the kernel and a slow app skips stale frames. The buffers are mapped
read-only into the owner while it streams. The pages are reference counted: stopping never takes a page away
under a mapping.

**Locks.** `cam_lock` (table, open, close, start, stop; a source's `start` and `stop` run under it), then the
kernel lock (indexes, frame headers and the closed mark; a few instructions, never across a copy).

**Ending a stream.** Contexts that may not sleep only mark the stream closed and wake the kernel task
`camera`, which stops the device. The task exists from the first registered camera on.

```mermaid
stateDiagram-v2
    [*] --> Open : C3_cam_open
    Open --> Streaming : CAM_IOC_START
    Streaming --> Open : CAM_IOC_STOP
    Streaming --> Gone : unplugged
    Streaming --> Denied : permission withdrawn
    Streaming --> Stopped : session locked or logged out
    Denied --> Streaming : START, once allowed again
    Stopped --> Streaming : START, once unlocked
    Gone --> [*] : close
    Open --> [*] : close or process exit
```

## App interface

| SDK (`meokit::camera`) | Kernel | Meaning |
|---|---|---|
| `camera::list()` | `C3_cam_list` `0x1090` | cameras present: id, name, busy, who holds it (system apps only) |
| `Camera::open(id)` | `C3_cam_open` `0x1091` | take the camera; this is the permission check |
| `drop(Camera)` | `close` | give it back; also when the process ends |
| `cam.modes()` | `CAM_IOC_MODES` `0xC310` | formats, sizes and frame rates |
| `cam.start(mode)` | `CAM_IOC_START` `0xC311` | stream; the three buffers appear in the app |
| `cam.stop()` | `CAM_IOC_STOP` `0xC312` | stop, keep the camera |
| `cam.frame(ms)` | `CAM_IOC_FRAME` `0xC313` | the newest frame not seen yet |
| | `CAM_IOC_CONTROL` `0xC314` | reserved: `-ENOTTY` |

Errors: `-EACCES` denied, `-EBUSY` held by another, `-ENODEV` unplugged or no such camera, `-ENOSPC` not enough
bandwidth, `-EPERM` / `-EPIPE` session not active or stream stopped by the system, `-EAGAIN` no frame in time.
The structures are in `sdk/include/camera.h`. The descriptor cannot be passed to another process.

The descriptor is **pollable** (`meokit::poll`): readable when a new frame is ready, hang-up when the camera was
unplugged, error when the system stopped the stream.

```mermaid
sequenceDiagram
    participant A as Camera app
    participant K as sys_cam + core
    participant S as source
    A->>K: C3_cam_open(id)
    Note over K: permission gate, session active, one owner
    A->>K: CAM_IOC_START(mode)
    K->>K: allocate 3 buffers, privacy_begin
    K->>S: start(mode)
    K-->>A: buffer addresses (read-only)
    loop every frame
        S->>K: camera_fill_buffer / camera_frame_done
        A->>K: CAM_IOC_FRAME
        K-->>A: buffer index, size, sequence
    end
    S->>K: camera_unregister (unplug)
    K->>S: stop, release
    K->>K: privacy_end
    A->>K: CAM_IOC_FRAME
    K-->>A: -ENODEV
```

## Permission

- `SBX_CAMERA` (key `camera`, "use the camera"), class `PERM_CAMERA`, checked in the system call gate of
  `C3_cam_open`. A sandboxed app is asked on first use; system apps, the Camera app among them, are not.
- **Withdrawal stops the stream at once.** The core listens with `sbx_on_change()` and reads the standing again
  with `sbx_query()`; the next frame request answers `-EACCES`.
- **Lock and log out** stop every stream, and nothing opens or starts while the session is not active.

## In-use sign

The core calls `privacy_begin(PRIV_CAMERA, app, uid)` before it starts a source and `privacy_end()` after the
source has stopped, on every path: stop, close, process exit, withdrawal, lock, unplug.

## The Camera app

System app, `rust/c3apps/src/bin/camera/`.

```
+--------------------------------------------------------------+
| [ Camera name      v ] [ 640 x 480   v ]           [ Mirror ]|  toolbar, 28 px
+--------------------------------------------------------------+
|                         preview                              |  fitted, never stretched
+--------------------------------------------------------------+
| [thumb]                      ( O )                           |  capture strip, 44 px
+--------------------------------------------------------------+
| 30 fps                                    Pictures/Camera    |  status bar, 20 px
+--------------------------------------------------------------+
```

- A dropdown with nothing to choose from is not shown. **Mirror** is pink while on, and disabled without a
  picture. The space around the picture is black, as around a video. Sizes are listed largest first; up to 640 x 480 a
  size is streamed as YUY2, above as MJPEG. Modes above 1920 x 1080 are not offered.
- The shutter, **Space** or **Enter** takes a photo at the camera's best mode (most pixels, MJPEG first). If the
  preview runs in another mode, the app changes mode, takes the first frame and goes back. A camera's JPEG is
  saved as it is, with missing Huffman tables inserted; YUY2 is encoded. The preview flashes white.
- An icon and one line in the preview say why there is no picture: `No camera`, `In use by <App>`,
  `Camera access is off`. A failed photo or save shows its reason in the status bar for 5 seconds.
- Opened again while it runs, it makes no second window: the menus bring the window forward, and one typed
  in a terminal hands over to the running app and ends.
- While the window is minimised the stream is stopped and the camera kept.
- The app lists the cameras every second (hot-plug).
- Frames are decoded on the interface thread, only the newest one. A decoder thread is **Planned** if real
  hardware shows it is needed.

Toolkit additions made for it: `Ui::shutter`, `Ui::picture_button`
([design-system.md](../ui/design-system.md)).

## The fake camera (test builds)

`make ... CAMERA_FAKE=1` (with `TEST=1` for the tests, in a `BUILD` directory of its own) adds
`kernel/camera_fake.c`: a source that draws color bars with a moving square, in YUY2 and as baseline JPEG. No
camera is present until the command says so:

| Command | Effect |
|---|---|
| `camfake plug [2]` | the first (or second) camera appears; the second one's JPEG frames carry Huffman tables, the first one's do not |
| `camfake unplug [2]` | it goes away, also while it streams |
| `camfake stall` / `resume` | streams deliver no frame / again |
| `camfake nobw` | the next start fails for lack of bandwidth |
| `camfake hold` / `release` | another program holds the first camera |

A normal image contains none of this. The number `0x109F` of the camera's block stays free: the fake camera is
driven by the command, not by a system call.

## UVC driver (`drivers/usb/usb_uvc.c`) - Planned

- **Descriptors.** Reads the full configuration descriptor and parses the VideoControl interface (to find
  the VideoStreaming interfaces that belong to it) and each VideoStreaming interface: uncompressed (YUY2)
  and MJPEG format descriptors with their frame descriptors (size, frame intervals, largest frame), and
  every alternate setting of the streaming endpoint with its packet size. Lengths are checked against the
  end of the descriptor before every read; an entry that does not fit is skipped, never trusted.
- **Negotiation.** `VS_PROBE_CONTROL` SET, GET, then `VS_COMMIT_CONTROL` SET with the chosen format, frame
  and interval. The camera answers with the packet size it needs.
- **Alternate setting.** Chooses the smallest alternate setting whose packet size is enough. If the
  controller refuses it for lack of bandwidth, the driver steps down: a longer frame interval first, then a
  smaller size, and reports `-ENOSPC` when nothing fits.
- **Reassembly.** Every payload starts with a header (2 to 12 bytes). The frame-id bit toggles at a frame
  boundary and the end-of-frame bit marks the last payload. Payload data is appended to the buffer of
  `camera_fill_buffer()`. A frame is **dropped** (`camera_frame_done(s, 0, 0)`) when the header reports an error, a packet
  had a transfer error, the data would overflow the buffer, or a YUY2 frame is not exactly
  `width * height * 2` bytes. A dropped frame costs nothing but the frame.
- **Stopping.** On close, permission loss, session lock or unplug: stop the endpoint, select alternate
  setting 0 (isochronous). No callback runs after the stop returns.
- **Transports.** Isochronous streaming endpoints (most webcams) and bulk streaming endpoints.
- **Known quirk.** Many cameras send MJPEG frames without Huffman tables (`DHT` segments). The kernel passes
  such frames on unchanged; the app's decoder falls back to the standard tables of the JPEG specification,
  and a saved photo gets the tables inserted (see [Formats](#formats-and-cost)).

### What the driver needs from the USB stack

The contract is `docs/usb-isoch.md` on branch `usb-isoch` (not merged, **not built yet**); branch `usb` has
control, bulk and interrupt transfers only. What the driver uses, as written there:

| Call | Use |
|---|---|
| `usb_config_desc(dev, &len)` | the whole configuration descriptor as the device sent it, sized from `wTotalLength`, at most 16 KB |
| `usb_desc_next(cfg, len, cur)` | walks that descriptor safely; the driver finds its VideoControl and VideoStreaming interfaces and all their alternate settings in the raw descriptor |
| `usb_claim_iface(dev, ifnum)` | in `attach` (called for the VideoControl interface): takes the streaming interfaces, so one driver instance spans them. Up to 8 interfaces per device can be bound (`USB_MAX_IFACE`) |
| `usb_set_interface(dev, ifnum, alt)` | opens the endpoints of that alternate setting; `USB_NOBW` when the controller has no bandwidth, in which case nothing changed and the driver steps down |
| `usb_iso_start(dev, ep, cb, arg)` / `usb_iso_stop(dev, ep)` | isochronous IN streaming |

Rules the driver follows:

- A claimed interface has **no open endpoints** until `usb_set_interface()` selects a setting.
- **Stop the stream before changing the setting**: `usb_iso_stop()`, then `usb_set_interface(.., 0)`.
- The callback gets batches of up to 64 packets, in order, each `{data, len, status, frame number}`. It runs
  under `usb_lock()` in **whichever task is processing controller events** (not always the `usb` task), so it
  must fit an 8 KB stack, be short, and call nothing that takes `usb_lock()`. `data` is valid only during
  the call. No callback runs after `usb_iso_stop()` returns, and on unplug the stream is stopped before
  `detach`.
- The **frame number is an estimate** (the controller's counter is read when the batch is collected). The
  driver never uses it to find frame boundaries; those come from the payload headers only. The frame's
  timestamp is the time the batch with its first payload was delivered.
- The callback copies payload bytes into the fill buffer, takes only the frame-buffer lock, and calls
  `poll_notify` when a frame is complete.

On amd64 the controller has an interrupt only through MSI (not yet tried on a real PC); without one it is polled
every 8 ms, and streaming then needs batched event handling first.

## Formats and cost

| Format | Use | Data rate |
|---|---|---|
| YUY2 | default preview, 640x480 at 30 | 614,400 bytes per frame, 18.4 MB/s |
| MJPEG | 1280x720 and 1920x1080 | set by the camera, a few MB/s |
| NV12, H.264 | later | |

A USB 2.0 isochronous endpoint carries at most 3 x 1024 bytes per 125 microsecond microframe, 24.6 MB/s.
Uncompressed 1280x720 is 1.84 MB per frame, so it cannot reach 30 frames per second over USB 2.0 (about 13
at best); larger sizes need MJPEG.

**CPU cost is not measured yet** (QEMU now, later a PC): YUY2 to RGB at
640x480, MJPEG decode at 720p and 1080p, per frame and as a share of one core. This document claims no
figures.

The pixel code is `rust/c3pixel` ([images.md](images.md)): `yuv` (YUY2 to RGB), `jpeg_enc` (photos from
YUY2), `mjpeg` (webcam frames as valid JPEG files) and `jpeg_dec` (preview and thumbnails). Integer arithmetic
only.

## Testing

| Layer | How |
|---|---|
| Core, system calls, SDK, app, in-use sign, hot-plug, lock | the fake camera: `CAMERA_FAKE=1 tests/run.sh camera` (`tests/cases/41_camera.py`) |
| Photo names | host tests of `rust/capture-core` |
| Image code | host tests of `rust/c3pixel` |
| Permission prompt and withdrawal for an installed app | **not covered**: needs a test package that asks for `camera` |
| UVC parser and reassembly | **Planned**: host tests over recorded descriptors and payloads |
| UVC driver end to end | **Planned**: a real USB webcam passed into QEMU with `usb-host` |

QEMU has no emulated webcam. On macOS, passing a real one through needs QEMU started with `sudo` and an
external USB webcam. **This has never been tried.**

## Next steps

1. xHCI isochronous transfers (`docs/usb-isoch.md` on branch `usb-isoch`, not merged).
2. The UVC driver and its host tests.
3. A real webcam through QEMU, then on a PC; CPU cost of preview and photo.

## Risks and open questions

- Isochronous transfers have never run here; the amd64 USB stack polls the controller every 8 ms, which
  streaming cannot use as it is.
- Memory: three buffers of up to 4 MB per stream, plus the app's decoded picture.
- A USB device controls every descriptor byte and payload header: the driver must be tested with hostile input.
- Open: should `C3_cam_list` be limited to apps whose manifest lists `camera`? Today every program gets ids and
  names; only system apps learn who holds a camera.
