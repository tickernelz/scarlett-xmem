<p align="center">
  <strong>scarlett-xmem</strong><br>
  <sub>The mapped-page memory arena behind <code>xmem.dll</code> for a retail Xbox Series build on a PC.</sub>
</p>

<p align="center">
  <a href="#01--how-it-works">How it works</a> ·
  <a href="#02--status">Status</a> ·
  <a href="#03--try-it">Try it</a> ·
  <a href="#04--documentation">Documentation</a> ·
  <a href="CONTRIBUTING.md">Contributing</a>
</p>

`scarlett-xmem` builds `xmem.dll`, the memory layer a retail Xbox Series build loads before any graphics work. It is one module of [scarlett-kit](https://github.com/tickernelz/scarlett-kit), which replaces the console runtime DLLs so the unmodified game executable boots on a PC through Wine and vkd3d-proton.

The console gives a game one memory space that the CPU and the GPU both address: pages are allocated by number, mapped and remapped, and a GPU heap reads the same physical pages the CPU writes. A PC has no such API. `xmem.dll` provides it with plain `VirtualAlloc` reservations: the CPU side is real private memory, and the GPU sees one window of it through one `OpenExistingHeapFromAddress` heap.

## `01 / how it works`

At init the DLL creates two placeholder reservations: one below 4 GiB, sized to the largest free run there, and one of 24 GiB at a free address. Both are split into windows.

| Piece | What it does |
|---|---|
| Low reservation | Below 4 GiB, measured 2046 MiB at `0x7ffe0000`, so the game's mappable allocations fit under the 32-bit ceiling |
| Big reservation | 24 GiB at a free address, for the game's 24 GiB mappable reservations |
| Window | A whole committed slice of a reservation, at most 4094 MiB because one heap cannot exceed `maxMemoryAllocationSize` |
| Physical page | A 64 KiB token shared by both reservations; mapping it to a VA copies that page's contents, so a CPU write through the VA is the write the GPU reads |
| Mirror | A second VA of an already mapped page: a private copy, filled lazily, never a second GPU-visible mapping |
| Adopted window | A private reservation the game owns, registered as a window without changing a byte inside it |

Every XMem call is answered from that model. A request larger than the arena returns the pages that fit, or an honest error, never a fake success. The per-call contract and the measured limits are in [docs/arena.md](docs/arena.md), [docs/windows.md](docs/windows.md) and [docs/physical-pages.md](docs/physical-pages.md).

## `02 / status`

| Area | State |
|---|---|
| Arena | Two reservations created; the low one sits below 4 GiB at 2046 MiB (measured) |
| Windows | Committed whole on the first map, `Base == AllocationBase`; 4094 MiB cap |
| Page mapping | Map, unmap and remap with the contents following the page; scatter; a real alias is refused by default, the mirror is opt-in |
| Adopted windows | 8 slots growing to 64, released from the game's own `VirtualFree` |
| Budget guard | Off by default; `XMEM_KIT_BUDGET_MB=338` arms it, and a trip exits 77 with one line |
| CPU host test | 116 checks pass in the default run; 156 with the mirror or eager mode, 172 with the 6,720-page bench, 248 with adaptive |

The arena probe proves the GPU sees CPU writes through a window heap (`Aliased 9/9`, negative control passes). The game's own canary on the same heap still reported `gpu_alias=0`, and the blocker at that point was outside this repository, in the graphics shim's descriptor translation. [docs/measurements.md](docs/measurements.md) lists every measured number and the run that produced it.

## `03 / try it`

On Debian or Ubuntu:

```sh
sudo apt-get install -y gcc-mingw-w64-x86-64 binutils-mingw-w64-x86-64 file bc wine wine64
git clone https://github.com/tickernelz/scarlett-xmem.git
cd scarlett-xmem
bash build.sh
bash test.sh
```

`build.sh` writes `xmem.dll`, `libxmem_kit.a` and the export tables; two builds in a row give the same sha256. `test.sh` boots a Wine prefix under `./.test-prefix` (gitignored) and runs the host test; the pass line is `RESULT: ALL PASSED (116 checks)`. [docs/build-and-test.md](docs/build-and-test.md) lists every mode and check count.

## `04 / documentation`

- [DESIGN.md](DESIGN.md): the design model, every measured number and the decision it forced, section by section
- [docs/arena.md](docs/arena.md): the two reservations, their sizes, and the heap limit
- [docs/windows.md](docs/windows.md): windows, adopted game reservations and the release hook
- [docs/physical-pages.md](docs/physical-pages.md): pfn tokens, aliasing, the mirror, and mappable reservations outside the arena
- [docs/diagnostics.md](docs/diagnostics.md): `xmem_kit_stats` and the per-frame budget guard
- [docs/measurements.md](docs/measurements.md): the arena probe and the game runs that changed the design
- [docs/build-and-test.md](docs/build-and-test.md): the build outputs, the test modes and the file-size budget

## `05 / contributing`

Build and test from a clean clone, the checks every change runs, and the code rules are in [CONTRIBUTING.md](CONTRIBUTING.md). Bug reports with a run log and DLL hashes, and pull requests that pass the checks, are the fastest way to help.

Where help is wanted:

- **The mirror write-back.** Whether the write-back must be bidirectional (canonical writes after a mirror exists) is an open measurement (DESIGN.md section 9).
- **Adopted windows beyond buffers.** The GPU reads an adopted window for buffers; a 2D texture is refused by vkd3d-proton today.
- **The budget guard in a real run.** The guard is proven on the CPU test; arming it in a game run needs the graphics shim's memstats call.
- **Another card.** Every number here is from one AMD GPU. A run log from NVIDIA or Intel, even a failing one, is evidence.

## `06 / compared with other projects`

Unified memory is where the ports diverge most. [TuxBox](https://github.com/brcly/TuxBox) maps one page at two addresses through a vectored handler, promotes the backing to a section when the CPU writes, and tells the GPU side the backing changed (`DESIGN.md` fact F10, TuxBox `f7afdd1` `private_views.rs:1-2` and `backing.rs:170`). The other route is a section mapped at two views, which this repository started from (the M1 design). Both were measured here:

| Approach | What the GPU reads | Result on this box |
| --- | --- | --- |
| One pagefile section at two views | zeros: the host-pointer import falls back without an error | Substituted 27/27 across the measured forms (`DESIGN.md` F6 for the definition, section 2 for the count) |
| A private page promoted to a section on write (TuxBox) | the section's pages, after the handler fires | needs the handler: no Win32 call maps one private page at two VAs (F10) |
| This arena: private memory, PFN tokens, windows | the same physical pages the CPU wrote through the VA | Aliased 9/9 on the probe, negative control passes (`02 / status`) |

The control difference is in the details that only show up in a measurement. A heap must start at its `AllocationBase`, be one committed region and stay within the size ceiling measured in F8; the low reservation must sit below 4 GiB because the game's own mappable allocations do (section 6); and a PFN is a token rather than `pfn-1 == slot`, because the game allocates 11,361 pages before it maps a range (`DESIGN.md` section 2, where a PFN becomes a token). Each of those is a decision with the run that forced it, and each is fixable in `xmem_arena.c` or `xmem_pages.c` here rather than in another project's fork. Honest limit: the game's own canary still reports `gpu_alias=0`, the blocker is outside this repository, and no frame has been presented, so the design argument is not yet a measured win.

## `07 / credits`

| Project | License | Used for |
| --- | --- | --- |
| [TuxBox](https://github.com/brcly/TuxBox) `f7afdd1` | Apache-2.0 | reference only: the vectored-handler and backing-promotion approach (`DESIGN.md` F10); no code copied |
| [vkd3d-proton](https://github.com/HansKristian-Work/vkd3d-proton) | LGPL-2.1 | the heap and host-pointer contract measured in `DESIGN.md` F5-F7; not vendored, not linked |
| [Mesa](https://gitlab.freedesktop.org/mesa/mesa) RADV 26.2.7 | MIT | the driver measured in `DESIGN.md` F7; not vendored |
| [Wine](https://gitlab.winehq.org/wine/wine) 11.21 | LGPL-2.1 or later | the test prefix of `test.sh` and the game; not vendored |

Nothing in this repository is third-party source: `build.sh` and `test.sh` need only mingw-w64 and Wine.

## `08 / license`

MIT, see [LICENSE](LICENSE). The GDKX headers and the game binaries are not part of this repository.
