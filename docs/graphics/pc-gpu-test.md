# Testing the GPU composer and the frame events on a real PC

The composer has run once on an Intel UHD 730, with a build started with `kexec`
([intel-render-design.md](intel-render-design.md#measured-on-the-pc)). Not every step here has been run.
The kernel and the files go onto a PC only after the safety audit of the exact build.

## What the PC needs

A test image built from the merged branch with `IGD=1 IGD_RENDER=1 IGD_AUDIO=1 AUDIO=1 KEXEC=1 COMPOSER_ROOT=1
COMPOSER_ROOT_TEST_IMAGE=1 IGD_LOST_RESTART=1`, and none of `TESTS`, `TEST_DEFS`, `IGD_RENDER_TEST`, `IGD_DUMP`, `DISK_INTERNAL_*`,
`DISK_PIN_*`, `KEXEC_TEST_STUCK` ([gpu-compositor.md](gpu-compositor.md#test-images-composer_root1)). `IGD=1` and
`IGD_RENDER=1` are both needed: without them the GPU is not stopped before a kernel reload.

Seven files, copied over SSH as root: `meo-vulkan.c3pkg`, `vkcompute.c3pkg`, `vk-triangle.c3pkg` (signed with the key
the image trusts, `tools/venus/package.py --arch x86_64`), `composer` (`tools/anv/build.sh`), `tools/pc-gpu-test.sh`, `tools/gpu-desktop.sh`
and `film.webm`.

The film is 30 s of 1280x720 at 60 pictures a second (1800 pictures) with a vertical bar that moves, so that a torn
picture is seen by eye. It is not in the repository (8 MB):

```sh
ffmpeg -f lavfi -i testsrc2=size=1280x720:rate=60:duration=30 -f lavfi -i color=white:size=16x720:rate=60:duration=30 \
  -filter_complex "[0][1]overlay=x='mod(t*640,W-w)':y=0:shortest=1" -c:v libvpx-vp9 -cpu-used 8 -deadline realtime -b:v 2M film.webm
```

Build the three packages and the composer from the same commit as the image, and sign the packages with the keys
of that build. Packages of an earlier build do not go with it: an image trusts its own test keys, and the window
layer inside `meo-vulkan` calls `C3_win_ctl` by number, which moved in interface version 8.

## Steps

**Step 0, before anything else: boot the stick, then look.** The image with the GPU parts is on the stick
itself. After it has started, the picture must be as with any other build (the desktop, whole, no torn or black
parts), and `dmesg | grep "\[igd\]"` must show the driver's line that it took the screen. If the picture
is wrong or the line is missing, run nothing of what follows. There is no second kernel to go back to by
switching off: the stick has to be written again with the plain image.

A kernel can be tried with `kexec` first: the stick then keeps its working kernel, and switching the PC off and on
brings that one back. A stick written with the GPU image itself has no other kernel on it. Either way nothing of
the GPU desktop starts by itself.

### The order of one sitting

Stop at the first result that is not expected, and save the kernel log (`dmesg > /root/gpu.log`).

0. **First, without the GPU**: what this image has that has not been tried on the PC yet.
   - HDMI sound: with a monitor that has speakers on HDMI, click the speaker on the bar. **Output** lists the
     monitor; pick it and turn the volume up and down: sound comes from the monitor (the tried PC has played it).
   - The sound menu: the same popup shows the volume, mute, one row per plugged output and **Sound settings...**,
     which opens the Sound page.
   - The capture bar: PrtSc or Super+Shift+5 opens it with Screen, Window and Area; **Capture** writes a PNG to
     `~/Pictures/Screenshots` and shows a thumbnail. There is no video recording on this machine (ARM64 only).
   - A picture from Files: double-click that PNG; it opens in Photos.
   - A song from Files: copy an MP3, FLAC, Ogg or WAV over (`scp -O`), double-click it; it opens in Music and is
     heard, and the sound menu shows its title.
   - Known fault (reported, not reproduced here): a double-click on a picture **on the desktop** may open Editor.

1. Put the files on the machine and install the packages (below). Then, in this order, by hand:
   1. `igdmode guarded`, then `igdperm` (about 20 s a submission in this mode).
   2. Read the `[igd-render] default image` lines: `grep "default image" /proc/syslog` or `dmesg`. A line that says
      `FALLBACK` means a context is loaded the old way: `igdiso` may then fail, and the composer still works as
      root. A line that says the end command is at the place means the image was not lengthened: the register leak
      fix has no effect. `igdaccess programs` stays off in either case.
   3. `igdmode normal` (the mode cannot be changed while the engines are in use).
   4. With the composer off: `igddeny look` (tries nothing, but takes the engines over and writes their set-up), then
      `igddeny`: PASS on both engines. It has never run on hardware
      ([what it tries](intel-render-design.md#the-deny-test)). On FAIL or INCONCLUSIVE save the log and stop.
      Note for `0x18590` and `0x185a0` whether the line of each engine says `direct` or `inferred`.
      Then `igdperm` again, `igdiso`, `igdspec`, `igdhang`: all must end in PASS.
      Then **`igddeny` once more**: `igdhang` has reset both engines, and the refusal must hold after that too. PASS on
      both engines, and the two registers hold what the first `igddeny look` showed.
   5. `/data/apps/vkcompute/app.elf` must print `vkcompute: PASS`; `/data/apps/vk-triangle/app.elf 20 1920 1080`
      must print "N frames in ..." with N above 0.
   6. Only then the composer, by hand (`gpu-desktop.sh on`).
2. A hang with the composer running. **Know before starting:** if an engine cannot be reset, a kernel built with
   `IGD_LOST_RESTART=1` restarts the machine after 60 s; fetch the log at once. Without it the machine stays up
   ([a lost GPU](intel-render-design.md#a-lost-gpu)). `igdhang` from a second root shell makes four hangs, each reset after
   2 s. The composer only waits; the kernel waits 500 ms for a frame (`proc/composer.c`) and gives the composer up
   at the third late one, until `composer reset`. Run `igdhang` three times: with the composer off; with it on and a
   still picture; last while a window is dragged. Expected in the log: `[compose] back to the CPU`, then
   `[compose] the composer is back`.
3. The film measurement, the script below, with the composer turned off first (`gpu-desktop.sh off`): it starts its
   own.
4. At the very end, the kernel reload while `vk-triangle` runs (docs/kernel/kexec.md; the send tool sends only a kernel
   whose SHA-256 is on the approved list).

From the computer that has the files (`scp -O`: the server speaks the classic protocol):

```sh
ssh root@PC 'mkdir -p /data/composer && chmod 755 /data /data/composer'
scp -O composer pc-gpu-test.sh gpu-desktop.sh film.webm meo-vulkan.c3pkg vkcompute.c3pkg vk-triangle.c3pkg root@PC:/data/composer/
ssh root@PC 'chmod 755 /data/composer/composer && pkg install /data/composer/meo-vulkan.c3pkg && pkg install /data/composer/vkcompute.c3pkg && pkg install /data/composer/vk-triangle.c3pkg'
```

Then, with the desktop signed in and in front of the screen:

```sh
ssh root@PC 'sh /data/composer/pc-gpu-test.sh'
```

It takes about 7 minutes. It asks for **F** to be pressed in the film window for the full screen runs (only a key
on the PC's own keyboard may make a window full screen); a run where nobody did is marked `window(noF)`. The table
is also in `/data/composer/result.txt`.

The script first runs `screenflip test` and `vkcompute`; if one fails, the composer is not started (`--force`
overrides, `--no-composer` leaves it out). It starts the composer with a time limit (`composer for 50`), ends every
program it started, and leaves the CPU desktop on the screen.

## Installing the graphics package

A check of the one-button install ([missing-drivers.md](../drivers/missing-drivers.md#the-graphics-package)). **Not run yet.** It
needs its owner at the machine, their go-ahead for that exact file and the safety audit of it first. The image is an
install build with `IGD=1 IGD_RENDER=1 MODULES=1 DRIVER_REPO=/data/drivers`, tried from RAM with `kexec` before anything
is installed, the old slot kept.

1. Note `uname -r`, `cat /proc/gpudesktop` and `pkg list`. If `meo-vulkan` is installed, remove it with the packages
   that need it: the CPU desktop within 5 s, `phase package`.
2. Copy the repository folder to `/data/drivers` with the modes of
   [missing-drivers.md](../drivers/missing-drivers.md#the-graphics-package).
3. Software, Drivers, as the ordinary administrator: "Intel graphics", "Driver available". Install, then Esc: nothing is
   installed.
4. Install with the password: "Starting", then no row within 75 s, a whole picture throughout, `phase on`, and
   `composer status` says composing with 0 failures.
5. Use the desktop for 5 minutes: move windows, play a video, lock and unlock.
6. Restart: `phase on` without a click, and no mark on the disk.
7. The way back without a hang: turn the setting off, write a mark without a second line, turn it on, restart: "Did not
   start". Remove, Install: `phase on`.

Save `dmesg` and `/var/log/composer.log` after steps 4, 6 and 7. Stop at the first torn, black or frozen picture: hold
the power button (the next start is on the CPU because of the mark), save the logs and report. Passed when steps 2 to 7
hold and the log has no `[igd]` fault line.

## The GT clock

`igdclock` reads only ([intel-render-design.md](intel-render-design.md#the-gt-clock)), so it may be run at any
point. On an idle machine, then beside a load, in two root shells:

```sh
igdclock
igdclock 10                             # shell 1
/data/apps/vkcompute/app.elf            # shell 2, several times within the 10 s
```

The shape of the output; the figures are examples, not measurements:

```
igdclock: actual 350 MHz, requested 350 MHz
igdclock: range RPn 350, RP1 1100, RP0 1300 MHz
igdclock: GT awake, RC6 enabled; ring 800 MHz, memory 3200 MHz
igdclock: the driver leaves the clock alone (built without IGD_CLOCK=1)
igdclock: limited now by none; since the machine or the firmware cleared it: none
igdclock: RP_STATE_CAP 0x0007161a RPNSWREQ 0x0a800000 RP_CONTROL 0x00000400 RPSTAT1 0x0000a800 LIMITS 0x00000000
igdclock: second 1: actual 350 to 350 MHz, mean 350 (12 of 190 samples awake), requested 350 to 350 MHz, limits none
igdclock: second 1: RC6 940 ms (178 of 190 samples), ring 800 to 4300 MHz, memory 3200 to 3200 MHz
...
igdclock: all: actual 350 to 350 MHz, mean 350 (120 of 1900 samples awake), requested 350 to 350 MHz, limits none
```

The last two lines of `igdclock` alone, and a second line after `all`, hold the registers and the sleep figures.

To tell the causes of a slow first calculation apart, run `igdclock 45` in shell 1 for each of these in shell 2:

1. after 30 s of nothing: `sleep 30; /data/apps/vkcompute/app.elf`
2. directly again: `/data/apps/vkcompute/app.elf`
3. after 30 s, with one core kept busy beside it: `yes > /dev/null &` (it prints its pid), then
   `sleep 30; /data/apps/vkcompute/app.elf`, then `kill <pid>`

Then compare the GPU's clock, the ring and memory clocks and the RC6 time in the seconds that hold the slow and the
fast calculation. Keep the whole output, the `RP_CONTROL` value included.

**Before such a kernel is used:** it is open whether changing only bits 10:9 of `RP_CONTROL` makes this chip take
requests ([intel-render-design.md](intel-render-design.md#asking-for-a-clock-igd_clock1)). Check with `igdclock` on
the PC first.

`igdclock` alone also says what the driver does with the clock. A kernel built with `IGD_CLOCK=1` (off by default;
[intel-render-design.md](intel-render-design.md#asking-for-a-clock-igd_clock1)) is tried after the runs above, with
the same three cases: under load the request and the actual clock must go to RP0, after 100 ms of nothing the
request must be RPn again, and the times must not differ between case 1 and case 2. Then `igdperm`, `igdiso`,
`igdspec`, `igdhang` and a `kexec` while `vk-triangle` runs, as for any kernel.

## Turning the GPU desktop on and off

`tools/gpu-desktop.sh` lies beside the composer on the machine. It must run as root:

```sh
ssh root@PC 'sh /data/composer/gpu-desktop.sh on'    # off, status
```

In the Terminal app: `su`, then `sh /data/composer/gpu-desktop.sh on`. `su` asks for root's password; root has
none on a new disk and is then refused, so set one once with `ssh -t root@PC passwd`. The composer goes on
running when that Terminal window or SSH session is closed. `on` runs `screenflip test` and `vkcompute` first and stops if one fails.
Nothing is remembered across a restart, and switching the machine off and on brings back a CPU desktop after any
hang.

## The composer by hand

```sh
composer mode scene          # or: composer mode windows   (applies to the next composer that attaches)
/data/composer/composer for 600 &
composer status              # "composing, N frames, M failures"
kill $(grep " /data/composer/composer$" /proc/procs | cut -d" " -f1)     # back to the CPU desktop
```

Nothing starts it at boot. When it is missing, fails or is killed, the display server draws on the CPU path as
always. **To go back** from a hang: `kill` as above over SSH; if the screen stays frozen, restart the PC; the test
image changes nothing on disk that starts the composer again.

In the kernel log (`dmesg`), look for: `[compose] COMPOSER_ROOT: a test image` (the right kernel); `[compose] the
composer ended` or `[compose] the late frame` (fallbacks); any `[igd]` or `[render]` line about a hang, a reset or
a lost engine.

## What to measure

| What | How | Compare |
|---|---|---|
| 60 fps film, dropped pictures | the table of the script | composer off, scene, windows; `clock` against `frames` |
| tearing | watch the white bar in the film | the same; with `screenflip on` as a further run |
| key to screen | `guiperf reset`, type in Editor, `guiperf` (line `keys`) | composer off against on |
| dragging a window | `guiperf reset`, drag for 10 s, `guiperf` (frame times, CPU of `gui`) | the same |
| idle CPU and memory | `guiperf reset`, wait 30 s, `guiperf`; `cat /proc/meminfo` | before a composer was ever started, and while one runs |
| window animations | open, close, minimise, restore, maximise, by eye | composer off against windows mode |

## The pacing switch

`video --bench frames|clock|shown FILE` plays from the start, prints the figures and closes at the end of the film,
and leaves no position behind ([video.md](../apps/video.md)). `clock` is one window buffer paced by the clock, as before
the frame events; `frames` (what a film plays with) is two buffers, the next picture as soon as one is free;
`shown` waits for every picture to be on the screen.
