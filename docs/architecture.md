# How lvda works

lvda splits into a **control plane** and a **display plane**:

- `/dev/lvda` — a miscdevice taking three ioctls (`ADD`, `REMOVE`, `VERSION`).
  This is where monitors are created and destroyed.
- `/dev/dri/cardN` — one persistent, display-only DRM card. It registers once
  at module load and never re-registers; monitors come and go as *hotplug
  events* on its connectors, exactly like cables on a physical GPU.

The split matters: compositors enumerate DRM cards at session start and react
badly to whole cards appearing and disappearing. A persistent card whose
connectors flip between `connected` and `disconnected` is the path every
compositor already handles well.

## DRM topology

The card carries `lvda_max_monitors` (module param, 1..32, default 1)
identical slots. Each slot is a full, statically allocated DRM pipe:

```mermaid
flowchart LR
    subgraph card["/dev/dri/cardN — persistent lvda card"]
        direction LR
        subgraph slot["slot i (one per pool entry)"]
            P["primary plane<br/>lvda-primary-i"] --> C["CRTC<br/>lvda-crtc-i"]
            U["cursor plane<br/>lvda-cursor-i"] --> C
            C --> E[encoder] --> N["connector<br/>Virtual-(i+1)"]
        end
    end
    ctl["/dev/lvda<br/>control ioctls"] -. "ADD lights a slot up<br/>REMOVE / close reaps it" .-> card
```

- **Primary plane** — accepts LINEAR buffers always, plus any injected
  scanout modifiers (see [zero-copy](#zero-copy-scanout-and-capture)). No
  scaling: the framebuffer must match the mode.
- **Cursor plane** — up to 256×256 ARGB. The compositor moves the hardware
  cursor without re-compositing the whole frame, and capture composites it
  into the stream.
- **Connector** — `DRM_MODE_CONNECTOR_VIRTUAL`, named `Virtual-1` …
  `Virtual-N`. Reports `disconnected` until a monitor is up; while up, its
  probe returns exactly one mode — the requested one.
- **CRTC vblank** — on Linux ≥ 7.0, emulated with the DRM vblank timer.
  With `VRR_ENABLED` off, a timer fires at the mode's refresh and flips
  complete on the next tick. With it on, the periodic timer stops and each
  flip produces one vblank: immediately if a full mode period has passed
  since the previous one, otherwise when it does. Flips are never delayed,
  only capped at the mode's refresh. A synthetic counter keeps sequence
  numbers at exactly +1 per flip. Ported from Vibeshine's VKMS fork
  (GPL-2.0+). Older kernels get a driver-owned fixed-rate timer, as in the
  pre-7.0 upstream VKMS driver, and report `vrr_capable = 0`, so
  compositors do not enable VRR there.

## Monitor lifecycle

A monitor is owned by the `/dev/lvda` file description that added it. The open
fd **is** the liveness signal — there is no heartbeat, no watchdog, no state
file to go stale.

```mermaid
sequenceDiagram
    participant S as Sunshine (prep cmd)
    participant C as lvda-ctl
    participant K as lvda (kernel)
    participant W as compositor

    S->>C: lvda-ctl up  (mode from SUNSHINE_CLIENT_*)
    C->>K: ioctl(LVDA_IOC_ADD) on /dev/lvda
    K->>K: pick free slot, synthesize EDID
    K-->>W: hotplug uevent — Virtual-1 connected
    C->>C: fork daemon, park on the open fd
    C-->>S: added: /dev/dri/cardN connector=Virtual-1
    W->>K: probe → one exact mode → atomic modeset
    loop every frame
        W->>K: scanout (atomic commit)
        Note over K: capture reads the same buffer zero-copy
    end
    S->>C: lvda-ctl down  (undo cmd)
    C->>C: SIGTERM daemon → fd closes
    K-->>W: hotplug uevent — Virtual-1 disconnected
```

`close(2)` on the owning fd — explicit `down`, daemon killed, process crash,
OOM kill, anything — triggers `lvda_release_owner()`, which reaps every
monitor that fd added and fires the disconnect hotplug event. A monitor can
never outlive its owner.

A host that holds the owning fd can change the monitor's mode in place with
`LVDA_IOC_SET_MODE` (protocol ≥ 2.5): new size, refresh and HDR/10-bit flags,
same connector, CRTC and EDID identity (client id, name, physical size). The
connector stays connected; a hotplug event tells the compositor to re-probe
the connector, whose mode list now holds only the new mode. This avoids the
disconnect and reconnect that `REMOVE` + `ADD` would cause.
`lvda-ctl` does not expose it, since its daemon owns the fd; hosts that open
`/dev/lvda` themselves (such as Polaris) can call it directly.

### Shutdown

A reboot notifier runs after userspace has been stopped and before devices
shut down. It unplugs the card (later ioctls fail with `ENODEV`), turns every
monitor off and drops lvda's own references to presented framebuffers, so no
PRIME-imported buffer of a render GPU is still held when that GPU's driver
shuts down.
PUT 177>:

## EDID synthesis

Each `ADD` synthesizes a complete EDID for the requested mode
(`module/lvda_edid.c`, kernel-agnostic — the same code builds into the host
test harness):

- The exact timing is generated with **CVT-RB** and placed as the preferred
  detailed timing descriptor. Timings whose pixel clock exceeds the DTD limit
  are carried in a **DisplayID extension** instead.
- `LVDA_F_HDR` declares HDR10/PQ + BT.2020 + 10-bit; `LVDA_F_10BPC`
  advertises 10-bit color for SDR.
- The 16-byte **client id** keys the monitor's EDID identity (vendor/serial).
  EDID bytes are a *pure function* of `(client_id, width, height, refresh,
  flags, physical size, name)` — no randomness, no state. The same client at
  the same mode always produces byte-identical EDID, so the compositor
  recognizes the monitor across sessions and keeps its scale, position, and
  color settings.

Golden vectors for the synthesizer live in `tests/host/vectors/`; the
conformance suite (`tests/host/test_edid`) compiles `lvda_edid.c` directly on
the host.

## Zero-copy scanout and capture

The driver never touches pixels. Three paths keep it that way:

1. **Compositor-allocated dumb buffers** (software rendering or fallback):
   LINEAR shmem buffers scan out as-is.
2. **PRIME import**: the card accepts dma-bufs exported by a render GPU, so
   the compositor can place a hardware-rendered buffer on the virtual monitor
   directly. The captured framebuffer re-exports as that same GPU buffer —
   the encoder reads video memory the render GPU wrote, with no copy in
   between.
3. **Injected scanout modifiers**: the primary plane always advertises
   LINEAR; to let the compositor scan out *tiled* render-GPU buffers, inject
   that GPU's format modifiers at load time:

   ```sh
   make -C tests/host scanout_modifiers_probe && tests/host/scanout_modifiers_probe
   #   -> options lvda scanout_modifiers=0x...,0x...
   ```

   The probe runs on the render GPU, filters its modifiers to single-plane
   layouts lvda can accept, and prints a ready-made `modprobe.d` line. Write
   it to `/etc/modprobe.d/lvda.conf` and reload the module.

Capture (Sunshine `kms`, ffmpeg `kmsgrab`) reads the live scanout buffer via
`drmModeGetFB2()` → DMA-BUF and hands it to the encoder. It needs
`CAP_SYS_ADMIN`, not DRM master — it never conflicts with the running
compositor.

### Presentation events (protocol ≥ 2.3)

Polling `GetFB2` on a timer grabs whatever buffer is current, so a frame
waits on average half a capture interval and timer drift duplicates or skips
frames. Two driver-private ioctls on the lvda DRM card (`uapi/lvda.h`, also
`CAP_SYS_ADMIN`) let a capturer follow the display instead:

- `DRM_IOCTL_LVDA_WAIT_PRESENT` blocks (up to 1 s) until the CRTC's
  presentation sequence moves past the caller's last one. The sequence
  advances once per completed commit touching that monitor — after the flip
  completes, i.e. on the emulated vblank — and carries a `CLOCK_MONOTONIC`
  timestamp.
- `DRM_IOCTL_LVDA_GET_FRAME` exports the newest presented primary
  framebuffer: sequence, timestamp, format, modifier, pitches/offsets and
  close-on-exec DMA-BUF fds, all describing the same presentation. An
  imported render-GPU buffer comes back as its original DMA-BUF (zero-copy).
  `EMPTY` means the CRTC is off.

Missed sequences are coalesced: a slow consumer always gets the newest
frame. The design follows Vibeshine's VKMS fork (`WAIT_PRESENT`/`GET_FRAME`).

Protocol 2.4 adds two things, both from the same fork:

- **Pending commits.** `WAIT_PRESENT` sets `LVDA_PRESENT_PENDING` while a
  commit touching the monitor has been submitted but not yet presented. A
  capturer can use it to hold a frame briefly when a newer one will replace
  it within a refresh period, instead of sending the older one.
- **Write fences.** With `LVDA_FRAME_REQ_SYNC_FILES` in `lvda_frame.request`,
  `GET_FRAME` also returns, per plane, a close-on-exec `sync_file` for the
  unsignalled write fences on the buffer, or -1 when there are none.
  Waiting on it before reading keeps the encoder from reading a buffer the
  compositor had already started drawing into again when `GET_FRAME` ran;
  it cannot cover writes that start later. The atomic commit already waited
  for the producer before the frame was presented, so -1 is the usual
  answer.

`lvda_frame` grew from 112 to 144 bytes for the fences. The DRM ioctl core
handles both sizes, so 2.3 binaries keep working unchanged and never receive
fences. A 2.4 binary on an older module must trust `sync_file_fds` only when
`LVDA_FRAME_SYNC_FILES` is set in `flags`.

Protocol 2.5 separates new frames from other presentations. `sequence`
still advances on every commit touching the monitor, including cursor
moves. The new `frame_sequence` in `lvda_wait_present` advances only when
what the primary plane shows changes: a different framebuffer, source or
destination rectangle, or visibility, a modeset, a colour-management or VRR
change, or a connector property change. A capturer that composites the
cursor itself, as Sunshine and Polaris do, can keep waking on `sequence`
and call `GET_FRAME` and re-import only when `frame_sequence` moved, so a
cursor move costs a cursor re-composite instead of a new frame import. A capturer
that does not draw the cursor can wait on `frame_sequence` alone with
`LVDA_PRESENT_REQ_FRAME`. `lvda_wait_present` grew from 32 to 48 bytes the
same way `lvda_frame` did; a 2.5 binary must trust `frame_sequence` only
when `LVDA_PRESENT_FRAME_SEQ` is set in `flags`.

## Observability

| Where | What |
|---|---|
| `lvda-ctl status` | Protocol version + every rendezvous daemon and whether it is alive |
| `/sys/class/drm/cardN-Virtual-M/status` | `connected` / `disconnected` per slot |
| `/run/lvda/card` | Card minor + connector name of the last `up`, for scripting |
| `/sys/kernel/debug/dri/N/monitors` | Whole-card table: slot, state, mode, flags, generation, connector, EDID length, client id (root, debugfs mounted) |
| `/sys/kernel/debug/dri/N/state` | Stock DRM atomic state: which CRTC is active, at what mode, scanning out whose framebuffer, `imported=yes/no` |

```
# cat /sys/kernel/debug/dri/0/monitors
slot state  mode                flags       gen  connector    edid client_id
0    active 2560x1440@120.000   hdr,10bpc   1    Virtual-1    128  deadbeef000000000000000000000000
```

`imported=yes` on the primary plane in `state` means the PRIME zero-copy path
is in use; `imported=no` means the compositor is handing lvda its own shmem
buffers (CPU copy on the render side).

## Stable ABI

`uapi/lvda.h` is the single source of truth, installed as
`/usr/include/lvda/lvda.h`. The module includes it — never re-declares it.
Struct sizes are locked by `_Static_assert`; the protocol version
(`lvda-ctl status` reports it) bumps on every ABI change.

Request bounds enforced at the ioctl:

| Field | Range | Notes |
|---|---|---|
| `width`, `height` | 1 – 8192 px | out of range → `EINVAL` |
| `refresh_mhz` | 1 000 – 1 000 000 mHz | 1–1000 Hz, millihertz precision; pixel clock beyond even DisplayID → `EOVERFLOW` |
| `phys_{width,height}_mm` | 0, or 10 – 2550 mm | 0 derives from pixel count at 96 DPI; rounded to EDID 1 cm granularity |
| `name` | ≤ 13 chars | EDID monitor-name descriptor capacity |
| `client_id` | 16 bytes | keys EDID identity |
| `flags` | `LVDA_F_HDR`, `LVDA_F_10BPC` | |
