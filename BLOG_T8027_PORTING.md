# Porting usbliter8 to T8027 (A12X / A12Z): A Hardware Debugging Retrospective on a 3.5 μs Window, 264 MHz Overclocking, and a 2D Ring-Phase Deadlock

> **Language**: **English** | [中文版](BLOG_T8027_PORTING_ZH.md)
>
> This post documents the engineering and debugging journey of porting `usbliter8` to Apple A12X / A12Z (`T8027`) from scratch, without any prior public reference implementation.
>
> **Development Timeline (2026-06-27 ~ 2026-07-22)**: June 27–28 established strict phase checkpoints and ZLP bridging; June 29–30 measured the `3.54 μs` execution window via low-disturbance Shadow Trace and achieved the first full bring-up on Fallback DFU by overclocking RP2350 to `264 MHz`; July 1 implemented runtime hot downclocking and resolved a 19-hour 2D ring-phase deadlock on the VDM DFU memory layout; July 4–22 eliminated reset-boundary false positives and finalized the custom USB request handler.
>
> **Collaboration Note**: The T8027 bring-up and low-level hardware debugging were led by **burnegg** with **GPT-5.5 (Codex CLI)** as the primary engineering assistant; clean repository curation and this retrospective write-up were organized and authored by **Gemini**.
>
> Written for technical readers familiar with the original [usbliter8 write-up](https://ps.tc/pages/blog-usbliter8.html) and upstream `1.0` codebase, this post focuses on **hardware state-machine modeling, low-disturbance microsecond timing instrumentation, RP2350 dynamic clocking and PIO divider engineering, the 2D modular phase solution, and unresolved hardware risks**.

---

## 1. Why Was T8027 Missing Upstream?

Upstream `usbliter8` supported A12 (`T8020`), S4/S5 (`T8006`), and A13 (`T8030`), leaving a single note for A12X/A12Z:

> *(A12X/Z can theoretically be supported as well, but it's not implemented yet).*

Once we started porting, it became clear this was far more than swapping address offsets:

1. **A12 Generation Name, A13-Class Return Protection (PAC)**: The original write-up notes that A13 introduced Pointer Authentication (PAC), which can easily give the impression that the entire A12 family lacks it. In reality, while the initial A12 (`T8020`) was ARMv8.3 without PAC enabled in SecureROM, **A12X / A12Z (`T8027`) — taped out months later — was the first Apple SoC to enable return-path PAC (`PACIBSP / AUTIBSP / RETAB`) in SecureROM**. Consequently, `T8027` cannot reuse the older `T8020` path and must follow the multi-stage asynchronous state-machine architecture used on `T8030`.
2. **Boot CPU Cluster Difference (`PCORE0` vs. `ECORE0`)**: Out of hardware reset, A13 (`T8030`) runs its boot ROM on an efficiency core (`ECORE0`), whereas A12X / A12Z (`T8027`) boots on a higher-clocked performance core (`PCORE0`). That seemingly small architectural detail later became the hardest timing barrier of the entire port.
3. **Two Distinct DFU Memory Layouts**: Early bring-up was conducted in a test environment with low-level observability (hardware rig details omitted here), initially targeting the **Fallback DFU layout** entered when storage/LLB validation fails. When we migrated to the **VDM DFU layout** entered via [Apple USB-PD Vendor Defined Messages](https://leo3418.github.io/asahi-wiki-build/hwusb-pd/) (e.g., `macvdmtool`), early heap allocations shifted downward by `-0x200` bytes — echoing upstream README's *"Do NOT enter DFU by breaking LLB"* note (note: physical button-triggered DFU has not yet been directly tested). That `-0x200` shift directly triggered the 19-hour 2D phase deadlock described in Section 6.

---

## 2. Mechanism Recap & Unified T8027 Stage Map

Before diving into the bottlenecks, let us align terminology with the upstream A13 implementation.

### The DWC2 3-Slot Ring Underflow Rule
Under the DWC2 USB controller's non-linear DMA pointer behavior documented upstream, each received `SETUP` packet advances `DOEPDMA` by its packet length (`+4` or `+8` bytes), while every **3rd packet** triggers a fixed **`-24`-byte wrap-around**:
- Three consecutive 4-byte packets write at `+0`, `+4`, `+8`, then wrap by `-24`, yielding a net step of `4×3 - 24 = -12` bytes (**amortized `-4` bytes per packet** toward lower addresses).
- Three consecutive 8-byte packets write at `+0`, `+8`, `+16`, then wrap by `-24`, yielding a net step of `0` bytes.

### Unified 4-Stage Pipeline (Compared to Upstream A13)

The slowest two days of development happened at the very start because we were tempted to chase downstream visible indicators (such as serial descriptor changes or custom request callbacks) before upstream prerequisites were verified. After learning that lesson, we enforced a strict rule: **never touch stage $k+1$ until stage $k$ is empirically closed**. The full sequence converges into four stages:

| Unified Stage | Primary Goal | Upstream A13 Equivalent | Key T8027 Differences |
| :--- | :--- | :--- | :--- |
| **Stage 1: Cleanup & Bridge** | Trigger early heap cleanup and reset DMA entry state | `dart_free` / `panic_cnt` and `reset_dma_buf()` (4-byte `OUT DATA1`) | A13 A/B testing showed T8027 requires a **ZLP (Zero-Length Packet)** at the `reset_dma_buf` bridge position to trigger the state transition reliably |
| **Stage 2: First Stream & Context Survival** | Cross the USB task's `task_struct` save area while preserving valid context and interrupts | Two-part `push_base` crossing `LR/SP` plus `critical_section_depth` reconstruction | `PCORE0` narrows the task running window to **`~3.54 μs`**, requiring RP2350 overclocking to **`264 MHz`** |
| **Stage 3: Long Backward Crawl & Phase Alignment** | Crawl ~`100 KB` downward from heap to BSS (~`26,000` packets) | Continuous 4-byte stream at amortized `-4 B/packet` | **Runtime downclocking back to `156 MHz`** with PIO-USB divider recalculation; final bridge uses mixed `4B + 8B` packets to rotate mod-3 phase |
| **Stage 4: IRQ Entry Commit & Handoff** | Update the BSS USB IRQ table entry, leading into ROM remap/restart and custom request handling | Mid-stream `bus_reset_ep0_reopen` + `fcall_crazy_transfer` (8-byte writes) + `ROM Restart` / `handle_usb_req` | Kept a **single continuous 32-bit stream** (no mid-stream EP0 reset), exposing a strict 4-word write-order constraint; `CUSTOM_DEMOTE` adds a direct register-write path |

---

## 3. Beating the Observer Effect: Low-Disturbance Shadow Trace & the `3.54 μs` Window

When we reached **Stage 2** (crossing the USB task's saved context region), standard debugging broke down due to the classic real-time **observer effect**.

### Why Regular Hardware Breakpoints Failed
USB packet reception, IRQ delivery, event signaling, and USB task bottom-half scheduling are asynchronous boundaries; multiple back-to-back packets can coalesce into a single scheduling epoch. Halting the CPU mid-stream with a conventional breakpoint destroys microsecond-level relative phase and invalidates any measurement.

### Building a ROM-VA Shadow Trace & Hitting ARM64 `WXN` Twice
To measure exact task-switching intervals without perturbing timing, we built a lightweight software instrumentation harness (**Shadow Trace**) during development:
- Using development-time page-table mappings, we kept target instructions executing at their original ROM virtual addresses while backing selected pages with SRAM shadow copies.
- Minimal trace stubs at task save/restore and USB bottom-half loop boundaries logged event tags alongside **`24 MHz CNTPCT_EL0` hardware counter timestamps** (`1 tick ≈ 41.67 ns`) into a ring buffer.
- The entire USB transfer ran at full speed, and the trace buffer was inspected only after completion.

Building the tracer itself hit two textbook ARM64 MMU pitfalls:
1. The first build immediately faulted with a **Data Abort** due to mismatched writable attributes on the trace buffer page.
2. Marking the shadow page read-write (`RW`) immediately converted the fault into an **Instruction Abort** — triggering ARM64 **`WXN` (Write implies Execute Never)**, which forbids instruction fetches from writable pages. Splitting the **executable code shadow page (`RX`)** from the **writable trace buffer page (`RW`)** finally produced clean, microsecond-accurate timelines.

### Measurement Result: A `~85-Tick` (`3.54 μs`) Window
Decoding the `CNTPCT_EL0` trace revealed a startling number: on T8027's `PCORE0`, each active execution window (running window) of the USB task lasts only **`85 ~ 86 ticks` (`~3.54 – 3.58 μs`)**:

```text
Timeline (24 MHz CNTPCT, 1 tick ≈ 41.67 ns)
────────────────────────────────────────────────────────────────────────────────►
        │◄────── ~3.54 μs (~85 ticks) ──────►│
        ▼                                    ▼
[Task Sleeping] ──► [USB Task Active (LR/SP in CPU regs)] ──► [Task Yields]
                            │                                      │
   OK  Window hit:  DMA crosses task_struct save area here         ▼
                    (Subsequent yield writes back valid PAC-signed LR/SP!)

   ERR Window miss: DMA crosses save area while sleeping ──► Resume reads dirty SP
                    ──► Synchronous alignment fault ──► Hardware sets DAIF (IRQs masked)
                    ──► DWC2 stops servicing packets; sequence terminates
```

Missing that `~3.54 μs` window causes task resume to load a corrupted stack pointer, immediately trapping into a synchronous alignment exception. Upon exception entry, ARM64 hardware masks interrupts via **`DAIF`**, silencing DWC2 permanently.

---

## 4. Crossing the `PCORE0` Timing Wall: Why RP2350 Must Run at `264 MHz`

This was the decisive **time/frequency-domain breakthrough** of the port.

### Dead End: Delay-Based Phase Shifting at `156 MHz` Hit Period Aliasing
Our first instinct was straightforward: if default `156 MHz` misses the `~3.54 μs` window, why not inject cycle-accurate delays to shift phase into it?

We wrote a cycle-counted delay primitive (`delay_4us_156mhz`, exact `624 cycles`). Surprisingly, inserting roughly `16 μs` of delay did not land inside the `~3.54 μs` active window — instead, it **skipped an entire scheduling period and landed back in the exact same bad phase (period aliasing)**.

Looking at the physical link mechanics clarifies why slowing down cannot solve this:
- **USB Full-Speed wire speed is fixed at `12 Mbps`** (a single Setup transaction takes ~`9–10 μs` on the wire regardless of MCU clock speed). What RP2350's clock frequency actually controls is the **MCU inter-packet software preparation, encoding, and handshake polling gap** between transactions.
- Meanwhile, the target's USB task does not wake on an independent free-running oscillator; it is **self-clocked and phase-locked to incoming packet interrupts**. Because `PCORE0` finishes its bottom-half work and yields in just `~3.54 μs`, the wider inter-packet gaps at `156 MHz` create a macro-phase mismatch against `PCORE0`. Adding positive delay only pushes work into subsequent epochs; the host had to **compress inter-packet gaps** instead.

### Breakthrough: `264 MHz` Overclocking + Two Controlled Falsifications
Because `PIO-USB` requires `clk_sys` to be an integer multiple of `12 MHz`, and Pico SDK supports automatic core voltage scaling (`SYS_CLK_VREG_VOLTAGE_AUTO_ADJUST`), we raised RP2350 startup frequency to **`264 MHz`**:

1. **Immediate resolution**: At `264 MHz`, the previously 100%-reproducible dirty-context alignment fault vanished completely; traces confirmed clean context save/restore inside the active window.
2. **A/B control (`156 MHz` vs. `264 MHz`)**: Dropping back to `156 MHz` with identical parameters and checking both the clean-return and exception-entry boundaries reproduced the failure 100% of the time.
3. **Falsifying pure software optimization at `156 MHz`**: Hoping to avoid overclocking altogether, we tested an aggressive software-only acceleration stack at `156 MHz`: placing hot paths in SRAM (`__not_in_flash_func`), locking interrupts, and **pre-encoding/reusing the SETUP token** (eliminating upstream `pio_usb_bus_send_token()`'s per-packet software `CRC5` and NRZI bit-stuffing overhead). **Every run still failed identically.**

That closed the hypothesis: **on T8027, `264 MHz` during Stage 2 is not an optional speedup — it is a hard physical prerequisite for clearing `PCORE0`'s `~3.54 μs` window.**

Later the same day, we resolved a second Stage 2 edge case where default fill values entered `enter_critical_section` and left interrupts masked. Shaping the Stage 2 transfer — **`749` four-byte advance packets $\to$ `1000 μs` sleep for task context write-back $\to$ `39` shaped packets aligned to `task_struct` fields** — steered execution through `exit_critical_section` with interrupts enabled (`CPSR.I/F` cleared), achieving our first full bring-up on the Fallback DFU baseline.

---

## 5. The 26,000-Packet Crawl: Runtime Hot Downclocking & PIO Divider Pitfalls

`264 MHz` unlocked Stage 2, but **Stage 3** has a completely different profile: at an amortized `-4 B/packet`, crawling downward across ~`100 KB` of SRAM from the heap to the BSS interrupt table requires roughly **`26,000` consecutive packets**.

Although a full `264 MHz` run did complete in control tests, running tens of thousands of packets overclocked introduces unnecessary margin risk across different RP2350 boards (note also that upstream `pio_usb_ll.h` comments flag RP2350-E9 GPIO leakage sensitivity at `264 MHz`). We therefore adopted a defensive hot-downclock design: **run at `264 MHz` only during Stage 2, then dynamically drop back to stock `156 MHz` right after crossing the context window**.

### Pitfall: Calling `set_sys_clock_khz()` Alone Breaks PIO-USB
A naive `set_sys_clock_khz(156000, true)` immediately breaks USB bit timing because `pio_usb_host_init()` pre-computes and caches four clock dividers (FS/LS TX and RX) inside `pio_port_t` at startup. Changing `clk_sys` underneath them stretches every USB bit period.

We implemented a dedicated runtime reclock sequence (`t8027_set_post_first_stream_clock()`):
1. Disable interrupts so USB frame timers cannot preempt mid-switch.
2. Pause the `tx`, `rx`, and `eop` PIO state machines.
3. Switch `clk_sys` to `156000 kHz` via `set_sys_clock_khz(156000, true)`.
4. Recompute and rewrite all four cached dividers in `pio_port_t` plus the active state machine clock divider registers.
5. Resume the three PIO state machines and re-enable interrupts.

### Hardware Quirk: Why Did the Status LED Change Color?
Once hot downclocking went live, the 26,000-packet stream ran smoothly — except the on-board RGB LED started glowing the wrong color. The cause was a classic clock-dependency oversight: **we recalculated PIO-USB's state machine dividers, but `led_init()`'s WS2812 NeoPixel PIO state machine kept its `264 MHz` divider!** When `clk_sys` dropped to `156 MHz`, every single-wire WS2812 pulse stretched, shifting the decoded RGB bit stream.

---

## 6. The Hardest 19 Hours: Migrating to VDM DFU & the 2D Ring-Phase Deadlock

After full bring-up on Fallback DFU, migrating to the **VDM DFU layout** (entered via [USB-PD VDM](https://leo3418.github.io/asahi-wiki-build/hwusb-pd/) / `macvdmtool`) triggered our longest bottleneck — a **19-hour deadlock** with a remarkably clean mathematical explanation.

### Symptom: `-0x200` Layout Shift -> "Static Memory 100% Correct, Live Execution 100% Fatal"
Because VDM DFU skips the storage/LLB failure fallback path, early heap allocations are smaller, shifting downstream structures downward by **`-0x200` bytes**.

Under 1D intuition, adjusting the Stage 3 transition packet count to re-align the Stage 4 start address should have sufficed. Instead, execution crashed deterministically at the final step — yet **post-mortem inspection showed every single byte of the 16-byte target in SRAM was 100% correct!**

The culprit was a **live consumer write-order race**:
- Stage 4 updates the active **USB IRQ table entry** (`struct irq_handler_ctx`) in BSS — 16 bytes (four 32-bit words): 64-bit **`handler.lo` / `handler.hi`** and 64-bit **`arg.lo` / `arg.hi`**.
- Because incoming USB packets themselves drive the write stream, **the IRQ dispatcher is live throughout the transfer** — every USB interrupt immediately reads and invokes `handler(arg)`.
- Old and new handlers share the same upper 32 bits (`handler.hi`), so **writing `handler.lo` activates the new handler instantly**.
- Under the shifted phase, the physical write order became **`arg.hi` $\to$ `handler.lo` $\to$ `handler.hi` $\to$ `arg.lo`**. The moment `handler.lo` landed, the very next USB interrupt invoked the new handler with a **half-written `arg` (missing `arg.lo`)**. Meanwhile, the host kept sending packets and finished writing `arg.lo` moments later, leaving post-mortem SRAM looking spotless!

We briefly suspected that hot downclocking back to `156 MHz` had made Stage 4 too slow. A control run keeping **`264 MHz` throughout** produced the exact same failure — ruling out timing and proving a **structural write-order constraint**.

### The Mathematical Solution: 2D Ring-Phase State & Orthogonal `4B / 8B` Packet Basis

Returning to first principles of the DWC2 controller, after sending $N_4$ four-byte packets and $N_8$ eight-byte packets (total $N = N_4 + N_8$), the exact closed-form DMA address is:

$$\text{DOEPDMA}(N_4, N_8) = B_0 + 4N_4 + 8N_8 - 24\left\lfloor \frac{N_4 + N_8}{3} \right\rfloor$$

The hardware state is therefore **two-dimensional**, pairing address position with the hidden **modulo-3 slot phase** $\phi_t \equiv N_t \bmod 3$. Defining the slot-adjusted virtual base $\tilde{c}_t = \text{DOEPDMA}_t - 8\phi_t$ yields two strictly linear, linearly independent step vectors:

$$\tilde{\mathbf{v}}_4 = (\Delta\tilde{c} = -4,\; \Delta\phi = +1), \qquad \tilde{\mathbf{v}}_8 = (\Delta\tilde{c} = 0,\; \Delta\phi = +1)$$

In other words, **each 8-byte packet contributes zero amortized net displacement while rotating the modulo-3 phase by `+1`!**

With pure 4-byte packets, displacement and phase are collinearly locked along $\tilde{\mathbf{v}}_4$. Plugging in the actual bridge numbers makes the solution immediately verifiable:
- **Pure 4B stream (`3089 × 4B`)**: crosses $\lfloor 3089/3 \rfloor = 1029$ wraps, lands at $B_0 + 12356 - 24696 = \mathbf{B_0 - 12340}$, with phase $\phi = 3089 \bmod 3 = \mathbf{2}$ (fatal order).
- **Hybrid stream (`2 × 8B + 3085 × 4B`, `3087` packets total)**: crosses the exact same $\lfloor 3087/3 \rfloor = 1029$ wraps, has the exact same forward sum $2\times 8 + 3085\times 4 = 12356$, lands at the **exact same address $\mathbf{B_0 - 12340}$**, yet rotates the phase to $\phi = 3087 \bmod 3 = \mathbf{0}$!

Mapping DWC2's 12-byte sawtooth wrap (`+0, +4, +8` within a group; `-12` between groups) onto the 16-byte `irq_handler_ctx` makes the reversal crystal clear:

```text
Memory Layout (16B): [ -0x08 ] [ -0x04 ] │ [ +0x00: handler.lo ] [ +0x04: handler.hi ] [ +0x08: arg.lo ] [ +0x0C: arg.hi ] │ [ +0x10 ] [ +0x14 ]
                                         └──────────────────────────── struct irq_handler_ctx ─────────────────────────────┘
DWC2 Rule: Each group of 3x 4B packets writes upward (+0, +4, +8), then wraps by -24 (next group starts 12B lower).

ERR Misaligned phase (pure 4B, 3089 pkts, 12B boundary cuts at +0x00):
    Group k   (first):                                                                                 (1)[+0x0C: arg.hi] ─► [+0x10] ─► [+0x14]
    Group k+1 (next):                    (2)[+0x00: handler.lo!] ─► (3)[+0x04: handler.hi] ─► (4)[+0x08: arg.lo]
    ► Failure: Writing (2) handler.lo activates the new handler immediately before (4) arg.lo is written!

OK  Phase-rotated via hybrid bridge (2x 8B + 3085x 4B = 3087 pkts, 12B boundary shifted to -0x08):
    Group k   (first):                                           (1)[+0x04: handler.hi] ─► (2)[+0x08: arg.lo] ─► (3)[+0x0C: arg.hi]
    Group k+1 (next): [-0x08] ─► [-0x04] ─► (4)[+0x00: handler.lo (atomic commit switch!)]
    ► Clean commit: handler.hi and full 64-bit arg land first; (4) handler.lo commits atomically last!
```

Swapping pure 4-byte packets for `2×8B + 3085×4B` inside the bridge helper (`t8027_setup_p6_to_p7_hybrid_reach`) broke the 19-hour deadlock on the very first run.

### An Honest Architectural Note: Could Upstream's `fcall_crazy_transfer` Also Work?
Readers who know upstream A13's `exploit.c` may rightly ask: *upstream A13 calls `bus_reset_ep0_reopen` after BSS writes and then uses `fcall_crazy_transfer` with 8-byte packets to write 64-bit `arg0` and 64-bit `pc` atomically — why did T8027 split `irq_handler_ctx` into four 32-bit writes instead?*

To be completely candid:
- Once our continuous stream was working end-to-end, we stayed on a **single continuous 32-bit mapping stream** to avoid introducing an extra mid-run EP0 reset boundary and DMA re-initialization variable; that design choice is what brought the 32-bit write-order constraint to the surface.
- In principle, **adapting upstream A13's post-reset 8-byte write path (`fcall_crazy_transfer`) may well be another viable route on T8027** (subject to verifying mid-run EP0 reset determinism and 8-byte slot alignment). We overlooked testing that alternative during development and gladly leave it open for interested readers and contributors to investigate.

---

## 7. Finalizing the Handler & Known Unresolved Risks

Once the IRQ entry committed cleanly, the remainder followed upstream's ROM copy/remap restart flow into the patched DFU environment (`PWND:[usbliter8]`) with custom USB request handling (`usb_req_handler`).

The final wrap-up covered three areas:
1. **Eliminating reset-boundary false positives**: Repeated reset validation runs separated stale flashing/tooling artifacts from genuine target execution boundaries.
2. **Completing `usb_req_handler` for T8027**: Added conditional compilation switches and T8027 offsets; unlike upstream's ROM helper calls, `CUSTOM_DEMOTE` on T8027 adds a **direct hardware register write path**, while `CUSTOM_BOOT` follows the PAC-aware return convention.
3. **Cleansing the repository**: Stripped ~20,000 lines of development scripts, trace logs, debug-stop macros, and unused headers (while retaining the `133 μs -> 1000 μs` context-repair wait bump on A13).

### Known Unresolved Issues & Risks
Before using this code, two real engineering risks must be stated upfront (also highlighted at the top of `README.md`):
1. **RP2350 Overclocking Risk (`264 MHz`)**: Even though the firmware drops back to `156 MHz` right after Stage 2, running RP2350 at `264 MHz` (with automatic core voltage scaling) exceeds rated specifications and carries inherent stability/thermal/RP2350-E9 risks across different boards and power supplies.
2. **Unresolved Apple USB-C Controller (ACE) Double-Initialization Bug after ROM Re-entry**: After `ROM Restart` re-enters SecureROM on T8027, Apple's USB-C controller chip (ACE) can encounter a double-initialization bug, causing subsequent USB functionality and `macvdmtool` VDM communication with ACE to malfunction. This issue is **currently unresolved** and carries real risk — proceed at your own discretion.

---

## 8. Lessons Learned: Four Rules for Human-AI Bare-Metal Debugging

Looking back on the entire port — especially the 19-hour 2D ring-phase detour — four general systems-debugging rules stand out:

1. **The Deterministic Divergence Criterion**: If a deterministic system has identical known state at a stage boundary and identical downstream inputs, yet produces different outcomes, there is only one mathematical explanation: **your state representation is not Markov-complete**. Stop tweaking downstream code and inspect upstream history for an orthogonal hidden degree of freedom.
2. **Never Patch Downstream Over an Unclosed Upstream Boundary**: Both humans and AI agents share a strong bias toward patching visible downstream symptoms. Breaking the pipeline into strict checkpoints with explicit negative oracles is the only reliable safeguard against burning hours in the wrong layer.
3. **Build Low-Disturbance Observability Before Making Physical Assumptions**: Without Shadow Trace + `CNTPCT_EL0`, we never would have seen the `~3.54 μs` window or confidently falsified software-only tweaks at `156 MHz`; without A/B clock controls, we could easily have blamed the VDM DFU write-order deadlock on hot downclocking.
4. **The Biggest Human-AI Bottleneck Is Unnamed Implicit Concepts**: In hindsight, "mod-3 ring phase + mixed 4B/8B basis" reads like a textbook linear-algebra exercise. Before it had a name (`slot phase`), human and agent talked past each other inside 1D mental models. Months later, when we abstracted this exact 2D phase-order problem into a de-identified black-box systems benchmark for newer frontier models, many still got trapped in 1D search loops — proving that true hardware breakthroughs rarely come from brute-forcing an old dimension, but from recognizing the physical constraints and expanding your state space and action basis.
