# HEVC on the console: where the time goes, and how to make it faster (2026-12-08)

HEVC was the slowest decoder on the console: with the three hardware threads the ADK's player gives FFmpeg, it
decoded 480p at 18 frames a second, short of real time, and 720p at 9. This is what the devkit says it spends that time
on, and what makes it faster. All numbers are the devkit's (192.168.11.237, kernel 17559) unless they say otherwise;
the clips are the check's (`tests/make_samples.sh`: x265 `fast`, 8-bit Main, 1.5 Mbit/s at 480p, 3 at 720p, 6 at
1080p, 60 frames).

## Short version

1. **The C code is slow on Xenon for two reasons GCC doesn't know about:** `mullw` takes 11 cycles and doesn't
   pipeline, and `lha` (a signed 16-bit load) is microcoded at 21 cycles, against about 2 for `lhz` or an add. HEVC's
   motion compensation, two thirds of the decode, is made of exactly those: 8 multiplies a pixel a pass, and `lha`
   for every tap of the second pass of a 2-D filter.
2. **Fixing that in C, bit-exact, makes HEVC 68-83% faster** (prototype below): 480p with the player's three threads
   goes from 18.4 to 33.6 frames a second, 720p from 9.4 to 17.0, 1080p from 4.4 to 8.0.
3. **Next, in order:** the same for the chroma filters and the bi-predicted and weighted paths; the player decoding on
   more hardware threads while a video plays; VMX128 motion compensation; and the toolchain (`lha` and the multiply
   costs in xsdk's GCC patch), which would help every decoder, libswscale, Skia and the runtime at once.

## What the console spends HEVC's time on

**Thread layouts** (`hevcbench`, decode only, frames a second; `player` is the ADK player's layout: FFmpeg's threads on
hardware threads 3, 4 and 5, the decode called from 3):

| clip | 1 thread | player, 3 on 3-5 | 4 on 2-5 | 5 on 1-5 | 6, all | 6, slice threading only |
|---|---|---|---|---|---|---|
| 480p | 11.9 | 18.4 | 22.7 | 28.3 | 30.1 | 20.1 |
| 720p | 5.9 | 9.4 | 11.8 | 14.8 | 17.5 | 11.5 |
| 1080p | 2.8 | 4.4 | 5.8 | 7.0 | 8.4 | 7.2 |

- Frame threading scales with the hardware threads it gets; slice threading (WPP) is worse at every size.
- Skipping the loop filter (`skip_loop_filter = all`, the player's first step when it falls behind) gained only 6-8%:
  deblocking and SAO are a small part on the console. Skipping the non-reference frames as well (its second step)
  doubles the packets a second but shows 25 of 60 frames.
- `AV_CODEC_FLAG2_FAST` changes nothing for HEVC.
- Throughput per pixel is the same at every size (4.9, 5.4 and 5.8 Mpixel/s with 1 thread), though a 480p frame fits
  the 1 MB L2 and a 1080p one doesn't: HEVC isn't waiting on memory, it's computing.

**The profile** (`xbdm_profile.py`, 720p on one thread, 344 samples of the decoding thread):

| | console | PC (gprof, the same C code) |
|---|---|---|
| motion compensation (luma `put_*luma*`, `qpel`) | ~60% | |
| motion compensation (chroma) | ~4% | |
| motion compensation, all | **~65%** | 44% |
| CABAC and syntax | ~13% | 30% |
| transform (IDCT, residual) | ~8% | 6% |
| loop filter and SAO | ~4% | 17% |

The top functions: `put_uni_luma_hv_8` 15%, `put_luma_hv_8` 10%, `put_hevc_qpel_bi_hv_8` 9%,
`put_hevc_qpel_uni_v_8` 6%, `put_uni_luma_w_hv_8` 5%.

**Instruction costs** (`micro.c`, 20 million passes of 8 instructions, cycles each at 3.2 GHz, the loop included):

| instruction | cycles |
|---|---|
| `add`, `extsb`, `slwi` + `add`/`subf` | 1.6-1.8 |
| `lbz`, `lhz` | 2.4-2.9 |
| `mulli` (by a constant) | 7.2 |
| `mullw`, independent or chained alike | **11.2** |
| `lha` | **21.3** |
| VMX `vaddshs`, `vslh` (8 halfwords each) | 1.5 |

The C filter (`LUMA_FILTER`, `QPEL_FILTER`) is 8 multiplies by coefficients from a table, so `mullw`: 90 cycles a
pixel. The second pass of a 2-D (hv) filter reads its 16-bit intermediate rows with `lha`: another 170. GCC uses
`mulli` for a constant (`x * 58`), as its Cell cost model thinks a multiply is cheap.

## The prototype

Three steps over `17dc4b7`, each measured on the devkit (frames a second, player layout / 6 threads):

| | 480p | 720p | 1080p |
|---|---|---|---|
| `17dc4b7` | 18.4 / 30.1 | 9.4 / 17.5 | 4.4 / 8.4 |
| 1. coefficients in locals, not reloaded each pixel | 18.5 / 30.1 | 9.5 / 17.6 | 4.5 / 8.4 |
| 2. + 2-D filters' intermediate rows as `int32_t` (no `lha`) | 23.8 / 38.1 | 12.0 / 21.9 | 5.6 / 10.4 |
| 3. + the three luma phases as shifts and adds | **33.6 / 51.6** | **17.0 / 29.9** | **8.0 / 14.5** |

- Step 1 took 19 of the filter's ~50 instructions a pixel away and changed nothing: the cheap instructions aren't
  where the time is.
- Step 2 is a type: the horizontal pass's results (-6120 to 22440 at 8 bits) fit 16 bits, so 32-bit rows change no
  value, and the second pass loads them with `lwz`.
- Step 3 writes HEVC's luma filters out: 58x = (x<<6) - (x<<2) - (x<<1), and so on.
- All three decode bit-exactly as before: the PC's build of the prototype gives the same frame MD5s for every frame of
  `hevc_480.mkv`, `hevc_720.mkv`, `hevc_1080.mkv` and `h264_480.mp4`.
- After step 3 the profile (394 samples, 720p, one thread) still has luma motion compensation on top, at about 45%
  (`put_uni_luma_hv_8` 12%, `put_hevc_qpel_bi_hv_8` 8%, `put_luma_hv_8` 6%), then CABAC and syntax about 15%
  (`ff_hevc_hls_residual_coding` 7%, `get_cabac` 6%), the IDCTs about 9%, chroma 7%, and `copy_forward` (memcpy)
  4%.
- The prototype is `results/2026-12-08-devkit/hevc-mc-prototype.diff`. It isn't the change to make as it is: it picks
  the phase from the coefficients (`f3 == 58`) inside the template HEVC shares with VVC, where that test could match
  another filter. Done properly it belongs in `libavcodec/ppc/hevcdsp.c`, as functions for each phase set into
  `HEVCDSPContext` for `HAVE_VMX128`, leaving the shared templates as they are.

## What to do next

1. **Finish the C version, in `ppc/hevcdsp.c`** (FFmpeg-xenon): the luma filters per phase as in the prototype; the
   chroma (epel) filters the same way (7 phases of 4 taps); `int32_t` intermediates; and the bi-predicted and weighted
   functions, which read their other prediction (`src2`, `int16_t`) with `lha` for every pixel. Check with `ffcheck`
   (bit-exact) and `hevcbench`.
2. **The player (ADK `native/media/adk_media.c`):** while a video plays, the UI and render threads have little to do;
   FFmpeg on hardware threads 1-5 instead of 3-5 decodes 50% more (28.3 against 18.4 at 480p before the prototype).
   The conversion to BGRA on the CPU (libswscale, 33 frames a second at 480p on one thread on the console, on the same
   three threads as the decoder) should go to the GPU as YUV planes and a shader.
3. **VMX128 motion compensation:** VMX128 lacks AltiVec's integer multiplies (`vmladduhm`, `vmule*`, `vmsum*`), but
   the filters need only shifts and adds, which it has at 1.5 cycles for 8 halfwords. A vector filter does 8 pixels in
   about the instructions the scalar one needs for one.
4. **The toolchain (xsdk's `tools/toolchain/gcc-xsdk.patch`):** have GCC load a signed halfword as `lhz` + `extsh`
   instead of `lha`, and give `mullw`/`mulli` their real cost so it uses shifts for constants. The console's
   libavcodec has 10,169 `lha` and 14,660 `mullw`, libswscale 1,151 and 3,472; Skia and the runtime have their own.
5. **CABAC and the transforms** (~20% together) come after: the IDCTs multiply by their matrix (`mullw`), and
   `ff_hevc_deblocking_boundary_strengths` has 26 `lha`.

What to expect: with 1 and 3 done, 720p at 30 frames a second with the player's threads looks reachable; 1080p, at
14.5 with all six threads after the prototype, probably not on the CPU alone. 10-bit HEVC (Main 10) wasn't measured.

## Done (2026-12-08): items 1-4

- **1 and 3, motion compensation** (`ppc/hevcdsp.c`, `eef6e6a07a`): every 8-bit `put_hevc_{qpel,epel}_*` function
  (plain, uni, uni weighted, bi, bi weighted; h, v, hv) per filter phase in C, with shifts and adds for the taps and
  `int32_t` intermediates, the other prediction read as words; on top, VMX128 for the plain, uni and bi ones at widths
  8 and 16 to 64 (shifts, adds and saturating adds; 32-bit unpacks for the hv pass), falling back to C where a
  destination isn't 4-byte aligned. `ffcheck` passes all 52 on the devkit (`ffcheck-hevc-mc.log`), bit-exact against
  the PC's FFmpeg on five clips, among them a weighted fade (`weightp`/`weightb`) and one with 8x8 CUs and AMP.
- **2, the player** (ADK `065dca4`): FFmpeg decodes on hardware threads 1-5 (5 threads), and the frame goes to the GPU
  as its planes, converted by a shader (ADK `docs/media.md`).
- **4, the toolchain** (xsdk `f448464`): GCC tuned for the cell (as xsdk builds) loads signed halfwords as `lhz` +
  `extsh`, and costs `mullw` at 11 and `mulli` at 7. Built with it, libavcodec has no `lha` (10,169 before) and 4,873
  `mulli` (14,790); `mullw`, mostly multiplies by variables, barely moves (14,430 from 14,840). Built with it, `ffcheck` passes all 52 in
  Xenia (`results/2026-12-08-xenia/ffcheck-hevc-mc-newgcc.log`), bit-exact; it hasn't run on the console.

The devkit, frames a second (`hevcbench-mc.log` with the current toolchain, `hevcbench-mc-newgcc.log` with the new):

| | 480p | 720p | 1080p |
|---|---|---|---|
| 1 thread, 17dc4b7 | 11.9 | 5.9 | 2.8 |
| 1 thread, prototype step 3 | 20.2 | 9.9 | 4.7 |
| 1 thread, now | 32.7 | 16.3 | 7.5 |
| 1 thread, now, new toolchain | 34.5 | 17.2 | 7.9 |
| 5 threads (the player's), 17dc4b7 | 28.3 | 14.8 | 7.0 |
| 5 threads, now | 67.1 | 33.3 | 15.7 |
| 5 threads, now, new toolchain | 72.8 | 36.3 | 17.1 |
| 6 threads, new toolchain | 77.0 | 45.0 | 22.5 |
| 6 threads, no loop filter, new toolchain | 106.4 | 60.4 | 29.2 |

So 720p decodes faster than real time on the player's 5 threads, 10-20% faster, with nothing else running; 1080p
doesn't. Playing it in the player, with its UI and sound, wasn't measured. Next: CABAC and the
transforms (item 5), and the loop filter, which the last two rows put at about a quarter of the time.

## Done (2026-12-09): the transforms on the vector unit

At 1080p and 10 bits, a profile of one decoding thread (`tests/codecbench`, a cut of a 10-bit HEVC episode) put
the 32x32 inverse transform at 31% of the time, the 16x16 at 8% and adding the residual to the picture at 5%: the C
transform loads each table entry and multiplies with an 11-cycle `mullw`. `ppc/hevcdsp.c` now does the 8x8, 16x16
and 32x32 transforms and the residual's add in VMX128 (`hevc_idct_init_vmx128`). VMX128 has no integer vector
multiply, so the sums are in float, which holds every integer to 2^24 exactly: split once into even and odd rows, as
the C transform is, a sum has at most H/2 products of an entry (at most 90) by an input, so while no input exceeds
2^24 / (45 H) (11650 at 32x32) every partial sum is exact. They become integers again for the add, the rounding
shift and the saturation to 16 bits, as in C. A block with a larger input, in either pass, goes to the C transform;
only the rows and columns the C transform reads are read. Bit-exact: the 324 checks in Xenia and the 60 on 1080p
H.264 and HEVC cuts on the devkit pass.

On the devkit (`tests/codecbench`, 30-second 1080p cuts, frames a second):

| cut | 1 thread | 6 threads | 6 threads, no loop filter |
|---|---|---|---|
| HEVC Main, before | 7.0 | 19.3 | 26.3 |
| HEVC Main | 8.0 | 23.3 | 34.2 |
| HEVC Main 10 (a) | 5.9 | 18.1 | 23.7 |
| HEVC Main 10 (b) | 7.9 | 25.2 | 32.7 |

With the loop filter skipped, which the ADK's player does when it falls behind, all three now decode at about
24 frames a second or more. The loop filter (deblocking and SAO) is the largest piece left: a quarter of the time
at 8 bits.

## HEVC Main 10 on the graphics chip: what it would have to do (2026-12-31)

The processor alone decodes 1080p Main 10 at 16 to 20 frames a second (README.md). H.264's way, with the bitstream on the
processor and the samples on the graphics chip (`gpu/`), would leave it the parsing. The passes are written and exact on the devkit, 13 to 19 ms a picture of two films' cuts, and the ADK's player uses them ("Several pictures at once", below).

**What files use:** 24 cuts of 26 pictures from 24 films and episodes, 1920 wide, 10 bits, counted by a changed decoder on
the PC. All have 64x64 or 32x32 CTBs, 8x8 or 16x16 coding blocks at least, transforms of 4 to 32, wavefronts, at most 6
pictures in the buffer and 2 reordered. None has tiles, scaling lists, PCM, transform skip, lossless blocks, AMP or
weighted bi-prediction; weights in P pictures and SAO are common. The rest can stay with the processor.

| A picture (mean, 95th percentile) | I (31) | P (677) | B (2369) |
|---|---|---|---|
| 8x8 blocks predicted from pictures, of 32640 | 0 | 25452, 32444 | 31080, 32640 |
| ... from two | 0 | 0 | 19570, 31304 |
| their references at whole samples | 0 | 9717, 27744 | 18712, 40921 |
| ... between samples one way | 0 | 9967, 15524 | 19040, 29916 |
| ... both ways | 0 | 5767, 16268 | 12899, 29163 |
| 4x4 blocks with coefficients | 37480, 75472 | 19565, 40206 | 4636, 16050 |
| intra luma transform blocks | 11327, 32532 | 934, 3048 | 3, 0 |
| steps they take, each after its neighbours | 951, 1816 | 101, 371 | 0, 0 |
| 4-sample edges to filter | 51534, 91272 | 35371, 61939 | 16044, 33884 |

So three pictures in four are B pictures: motion compensation with little else.

**The probe:** `tests/hevcmc` predicts pictures from real pictures' vectors (dumped by the same decoder, a vector pair for
each 8x8 block; the files aren't in the repository) and made-up references, against the standard's arithmetic in plain C.
One shader does every fraction of its kind, with the taps read from a table: a kind is whether a reference is filtered
across, down or both, so there are 4 for one reference and 16 for two, and blocks stay in the picture's order. On the
devkit four pictures came out right to the bit (`results/2026-12-31-devkit/hevcmc.log`), but for one check of the 800 rows' picture,
where the test drew the order of blocks of the one before, with 808 rows; put right since: all 16 checks
pass on the devkit, at the same speeds (`hevcmc-again.log`).

| 1920x800 or 808, on the devkit, luma and chroma | P, 18528 blocks from one | B, 7717 of 24240 from two | B, 15423 of 24000 from two |
|---|---|---|---|
| 4 samples across a point, 64 registers | 2.6 ms | 5.7 ms | 7.0 ms |
| 8 across for one reference | 3.7 ms | 6.7 ms | 7.4 ms |
| the same, 96 registers | 2.7 ms | 4.5 ms | 4.8 ms |
| the same, 64 registers, blocks in the order of coding, not of rows | 5.1 ms | 8.8 ms | 9.6 ms |
| the lists, one thread, one block at a time | 13 ms | 21 ms | 25 ms |
| plain C, one thread | 292 ms | 492 ms | 562 ms |

Blocks go in rows, then, and 96 of the 128 registers to the vertex shaders looked worth its cost for B pictures (not any more: "Registers are left
alone", below); points of 4 across haven't
been timed with 96. A picture may take 41 ms at 24 a second, and motion compensation is most of what B pictures need.

**The bitstream alone,** with the samples' work left out of FFmpeg's decoder and nothing recorded
(`codecbench-hevc10-parse.log`), two 10-second cuts of 1080p Main 10 on the devkit:

| Frames a second | First | Second |
|---|---|---|
| one thread | 30.7 | 53.0 |
| the player's six threads | 83.1 | 137.2 |
| the same, the loop filter skipped | 108.1 | 201.2 |

The whole decoder hasn't been timed on these two cuts; README.md has another's, 15.8 to 20.1 with frame threads.
Writing records and lists comes on top, and the player leaves the parser five threads, not six.

**How it would go,** decided from the above; built since, see below. FFmpeg's threads parse, one thread makes lists and the graphics chip does
the rest, as `gpu/h264_queue.c` has it. Streams with what the 24 files don't use stay with the processor.

- Samples of 16 bits, in rows, in the frames; the picture being made lies in 8x8 blocks until its last pass.
- The parser records dequantised coefficients (FFmpeg has them so), prediction units, intra blocks, edges and SAO: built, see below.
- Residual; motion compensation, with weights for P; intra by levels; every vertical edge and then every horizontal one, which HEVC's
  8x8 grid allows; SAO on the way into the frame, with the borders.
- To find out first: intra pictures' levels, 1816 at the 95th percentile, cost a barrier each, 6 to 10 us, so 11 to 18 ms; and memory, at
  6.2 MB a frame, twice H.264's. The player had 87 to 95 MB left with H.264.

**The records are there** (2026-12-31): `libavcodec/hevc_recorder.h`, in the format of `gpu/hevc_records.h`. With a recorder in
`hwaccel_context` the decoder parses and writes records, and makes the samples too only if asked. FFmpeg's threads do as
much of the work as they can, since H.264's lists are all made by one thread, 23 to 24 ms a picture:

- each intra block has its level, from the neighbours its mode reads, not from all it could;
- edges to filter are single words with their place, beta and tc, in rows, those with nothing to do left out;
- coefficients come as the 4x4 groups that have any, with a mask; a block with only the first one has it in its record.

Scaling lists need nothing further, as the coefficients are scaled already. Refused: anything but 4:2:0 of up to 12 bits, PCM,
lossless blocks, the range extensions, layers above the first and slice threads. Film grain is left out.

`tests/hevcgpu/records_check.sh` checks them on the PC. `rebuild.c`, written from the standard, makes the pictures from the records
alone, in the order of the design's passes and with the blocks of a level backwards; they have to be FFmpeg's to the bit. They
are for every picture of 20 films' cuts and three clips, and of the 13 small clips `make_clips.sh` makes with what films seldom use:
weights, scaling lists, transform skip, constrained intra, asymmetric partitions, slices with filters that stop at their borders, 8
and 12 bits. The records are the same with one thread and with frame threads, where the thread sanitizer finds nothing; with
broken packets every picture still ends, and the address sanitizer finds nothing. Tiles have had no clip. On the devkit
the pictures made from them are right too (below).

Intra pictures' levels, the first open question: 21 of them from those cuts, other cuts than the table's, take 685 levels in the
mean and 1265 at most. At 6 to 10 us a barrier that is 4 to 7 ms in the mean and 8 to 13 for the worst.

**The passes are there too** (2026-12-31): `gpu/hevc_gpu.c` with `hevc_lists.h`, and 155 shaders from `gen_hevc_shaders.py`
(`hevc_residual.py`, `hevc_motion.py`, `hevc_intra.py`, `hevc_filter.py`), of 53 registers and 1715 vector instructions at most. The way
through a picture is the one above:

1. the columns of the large transforms, then what is left of all: intra blocks' residual stays in a buffer of its own;
2. motion compensation, where a unit has weights only if they do something, and then the other blocks' residual on top;
3. intra a level at a time, with the residual;
4. edges across, then edges down;
5. SAO on the way into the frame, and the frame's borders.

- **Large transforms in floats:** a sum of 32 products goes over the 2^24 a float holds. Sums of more than four are kept in two parts,
  split at the shift that follows, so they are exact for every coefficient of 16 bits.
- **Exact or refused.** `hevc_gpu_prepare` returns why a picture can't be done, before anything is drawn, and it is the processor's:
  intra blocks whose neighbours are there in pieces (constrained intra), SAO that must stop at a slice's or a tile's border, more
  weights than there are rows for, references more than 64 MB apart, or lists that don't fit.
- **Registers:** the vertex shaders get 96 of the 128 while a picture is made. Two shaders need more than 48, so they run at half
  speed: `row32_8` and `row32_8_add`.
- A picture being made and its residual are 16 bits a sample in blocks of 8x8, the frames rows of 16 bits, about 6.9 MB each at
  1080p.

**Checked on the PC** by `tests/hevcgpu/gpu_check.sh`: `compute.py` writes the same shaders as C, and the driver runs over a stand-in for
the graphics chip (`tests/hevcgpu/pc`) that hides what is written until it is flushed, draws points backwards, and faults what is read or
written out of place, and any result a float had to round, so nothing depends on how the console rounds. After every pass the picture is compared with `rebuild.c`'s, and the frame with FFmpeg's. Exact: 142 pictures of
cuts from 20 films, none refused, and 40 pictures of each of the 13 small clips, where the one with slices is refused whole, for SAO, and
two pictures of the one with constrained intra. `extremes.c` puts random coefficients to both ends of 16 bits through every
transform, for intra and added to a picture. The clips and it reach all 155 shaders. The address and undefined behaviour sanitizers find nothing in the driver.

Those films' pictures take 880 draws, 124 barriers and 1.1 MB of lists in the mean over the films; 2078, 320 and 1.5 MB in the highest film's mean.

**In Xenia** the real shaders give the same (`tests/hevcgpu/build.sh`, `results/2026-12-31-xenia/hevcgpu-1.log` to `-5.log`): 30 pictures of
each small clip, 10 of a film's cut at 1920x808 and `extremes.c`'s 62625 blocks are all exact, with the same kinds of pictures refused.
Between them the five runs used all 155 shaders. Xenia's times say nothing of the console's.

All five were run again once the shaders had been made anew for what the devkit showed, next, and so were the PC's small clips (20 pictures of each).

**On the devkit** (`results/2026-12-31-devkit/hevcgpu.log`) all 16 checks pass and all 155 shaders ran: 36 pictures each of two
films' cuts at 1920x808 and 1920x800, 24 of each small clip (16 of the one all intra) with the same kinds refused, and 21375 of
`extremes.c`'s blocks. The GPU's milliseconds a picture, in the mean:

| | columns | motion | residual on top | intra | filter | SAO, frame, borders | together | lists, one thread |
|---|---|---|---|---|---|---|---|---|
| first film, 585 draws, 108 barriers | 0.72 | 3.68 | 2.32 | 8.09 | 0.69 | 3.63 | 19.1 | 10.1 |
| second film, 328 draws, 51 barriers | 0.19 | 3.37 | 0.70 | 4.05 | 0.40 | 4.29 | 13.0 | 10.2 |
| the same with 64 registers, not 96: first | 0.72 | 4.04 | 2.32 | 8.10 | 0.72 | 3.63 | 19.5 | 10.1 |
| second | 0.19 | 3.80 | 0.70 | 4.05 | 0.41 | 4.29 | 13.4 | 10.2 |

A picture may take 41 ms at 24 a second. The pictures are the cuts' first 36, one at a time with nothing else on the GPU, and
intra pictures take longer than the mean; the longest one wasn't measured. Intra is the most of it in the first film.

It wasn't right at first: shaders of two references gave wrong blocks, one of them 300 of its 532 in a picture, and the GPU hung
(`hevcgpu-address-before.log`, `-2.log`), none of which Xenia shows. An instruction read a fetch's address once more and the next one
wrote over it, before the fetch had read it (README.md, "An address register has to last"). `compute.py` holds such a register now and
checks its own output. And the borders' shader had room for one group of four elements where it writes in two, at widths that are
no multiple of 16. That the address is read late is what the fix suggests; the logs only show the blocks and the hang. `tests/hevcgpu`'s `step 1` finds a
draw that never ends; `step 2`'s hashes, to compare runs draw by draw, have not been compared since their buffers are cleared first.

**Several pictures at once** (`gpu/hevc_queue.c`): as H.264's queue, FFmpeg's frame threads parse, a thread of the queue's makes the
lists and hands them over in decoding order, and FFmpeg's frames are whole once `hevc_queue_wait` returns.

- **Each picture is made twice:** in 16 bits for the pictures predicted from it, and by a last pass in 8 bits, rounded, for the screen,
  laid out as H.264's frames are. A player shows Main 10 with what it has for H.264.
- **Memory only when drawn.** A 16-bit frame is taken as its picture is drawn, not when FFmpeg asks for one, so the frames that threads are
  still parsing cost nothing. As many as the stream says a decoder keeps, and one, lie in one piece within the 64 MB. The 8-bit ones are the caller's to hold, up to 32,
  allocated as they are needed.
- **Records come from pools** that all pictures share, a chunk at a time: one picture and a half at their largest, and a chunk for each
  picture. Only addresses are taken for that at first; memory comes as chunks are first handed out, 64 KB at a time, and stays. The cells' pool has
  all of its memory from the start, as the GPU reads it in one piece.
- **Lists grow.** A work's lists begin with 24 dwords for each block of 8x8, where the worst case is 54. A picture that needs more has its lists
  made again in a larger piece, half as large again or what it is known to need. `DEFINES=-DHEVC_LIST_START=2` has `play_check.sh` begin with so few that they have to grow.
- **How many frames the player may hold** `hevc_queue_ahead` says: what the stream needs is taken off, and what there was no memory for. A
  player that waits for a frame while it holds all the others is given up after 5 seconds, of waiting alone: a pause doesn't count.
- **Refused as a whole:** a picture that can't be made has no samples from FFmpeg either, so the stream is refused
  (`hevc_queue_refused`) and the player starts the processor's decoder. Constrained intra is refused at the first picture; slices whose filters stop
  at their borders only when they come. A reference that was never decoded gets another picture in its place.

`tests/hevcgpu/play_check.sh` runs it on the PC: every picture against FFmpeg's, then seeks and damaged packets, over the small clips; the
address, undefined behaviour and thread sanitizers find nothing. The same modes are in the console's test (`verify`, `abuse`, `play` in its `list.txt`).

**On the devkit** (`results/2026-12-31-devkit/hevcgpu-queue.log`) all 8 checks pass and every picture is FFmpeg's to the bit. How fast it goes, in
the mean a picture; the lists' and the GPU's longest in brackets:

| | FFmpeg's threads | Pictures a second | Bitstream alone | Lists | GPU | FFmpeg without the GPU |
|---|---|---|---|---|---|---|
| Main 10, 1920x800, 443 pictures of a film's heavy opening | 5 | 29.9 | 28.5 ms | 16.7 ms (41) | 24.7 ms (138) | 71.1 ms |
| the same (`hevcgpu-queue-six-threads.log`) | 6, one beside the lists' | 27.3 | 21.7 ms | 22.9 ms (74) | 24.3 ms (144) | 65.4 ms |
| the same | 4 | 28.1 | 32.1 ms | 17.3 ms (40) | 24.2 ms (135) | 79.4 ms |
| the same | 3 | 22.1 | 34.8 ms | 16.5 ms (37) | 23.0 ms (135) | 100.3 ms |
| Main 10, 1920x800, 236 pictures of another film | 5 | 55.2 | 8.2 ms | 12.2 ms (15) | 16.6 ms (98) | 40.7 ms |
| 1080p clip, 60 pictures | 5 | 42.1 | 17.4 ms | 18.1 ms (26) | 16.9 ms (109) | 33.8 ms |

The bitstream was the most of the heavy one, then; one picture may take the GPU three times its share of a second, which frames ready ahead have to cover.
The ADK's VideoApp played 45 seconds of that opening, sound and drawing included, with 1030 of 1081 frames shown and 2 late, 16 frames ahead
(`hevcgpu-queue-player-last.log`); it fell behind once, where four seconds in a row have 11.3 to 11.5 Mbit/s. With the processor's decoder it had shown 581,
82 of them late. A 1920x1080 cut at 25 frames a second and 4.2 Mbit/s had all 1057 shown, none late (`hevcgpu-queue-player-1080p.log`). `hevcgpu-queue-player.log`,
with 8 frames ahead, was slowed by screenshots taken meanwhile; `-ahead.log` is an earlier run with 16.

**A faster bitstream (2027-01-01).** A trace of each picture in the player showed the lists' thread and the GPU waiting for FFmpeg's threads, and samples
of those (`xbdm_profile.py`) three places that cost far more than they look:

- the recorder copied coefficients with `AV_COPY64U`, which the compiler makes eight stores of a byte each here (`-mstrict-align`): 23% of the samples in which a thread ran.
  Both sides are aligned, so it is `AV_COPY64` now;
- residual decoding cleared 64 bytes of flags with the vector unit, and 15% of the function's samples lay on its first such instruction; why
  it waits there wasn't looked into. Now the block's own groups are cleared, with plain stores;
- each coefficient's scale went through the stack, stored in 32 bits and loaded straight back. The product is made once a block.

| Devkit, 5 threads (`results/2027-01-01-devkit/`) | Pictures a second | Bitstream alone | Lists | GPU |
|---|---|---|---|---|
| the film's heavy opening | 37.7, before 29.9 | 19.8 ms, before 28.5 | 15.1 ms (34) | 22.3 ms (133) |
| 1080p clip | 46.4, before 42.2 | 13.3 ms, before 17.4 | 16.5 ms (22) | 15.4 ms (107) |

These are with 96 registers for vertex shaders; with 64, below, they are a little less. VideoApp now shows all 1081 frames of the opening, none late (`hevcgpu-player.log`), and the 1080p cut's 1057 (`hevcgpu-player-1080p.log`). On
the devkit nine clips are FFmpeg's to the bit, scaling lists and transform skip among them, and seeks and damage pass (`hevcgpu-verify.log`); so do VideoApp's checks
with an HEVC clip, but for the one that names the codec (`hevcgpu-player-checks.log`). FFmpeg's own decoding on the processor is no
faster for it.

**Registers are left alone (2027-01-01).** The passes took 96 of the 128 registers for vertex shaders at each picture's start and gave xsdk's 64
back at its end, a register at a time with the GPU idle, as xsdk's set-up does. The pictures were right, but what the title drew after them wasn't:
in VideoApp whole groups of 64 vertices went missing, 16 letters of a line, and coloured marks stood in rows 975 to 991. Screenshots
of the 1920x800 film on the devkit (`results/2027-01-01-registers/screens.txt`):

| | with marks | with letters missing from the title |
|---|---|---|
| 96 registers and back | 5 of 5 | 4 of 5 |
| 64 throughout | 0 of 5, and 0 of 8 with the final build | none |
| decoded on the CPU | 0 of 5 | none |
| H.264 on the GPU, 64 throughout | 0 of 4, and 0 of 6 with the final build | none |

So the split stays xsdk's. Why the chip loses them once the split is back isn't known. Over the same pictures it costs the GPU 22.8 ms a picture, not 22.3, in the film's opening, and 15.7, not 15.4, in the 1080p clip:
37.4 and 46.1 pictures a second, before 37.7 and 46.4 (`hevcgpu-play.log`). VideoApp still shows the film's 1081 frames in time (`player.log`), the 1080p cut's 1057 (`player-1080p.log`)
and the 960 of H.264 at 25 Mbit/s (`player-h264.log`); the nine clips are still FFmpeg's to the bit (`hevcgpu-verify.log`). The decoder's own checks look at its pictures
alone, and so never saw this: look at the screen too after a change to what the decoder sets.

**Less memory** (2027-01-01, `results/2027-01-01-memory`): lists that grow, and records' memory taken as it is needed. At 1080p a list has 3.0 MB, not 7;
the units, transforms and intra records of the heavy film took 3.3 MB of the 6.4 set aside. VideoApp on the devkit, lowest memory free:

| | Frames ahead | Before | Now | Shown | Late | Fewest frames in hand |
|---|---|---|---|---|---|---|
| 1920x800 film, 6.7 Mbit/s | 16 | 101 MB | 108 MB | 1081 of 1081 | 0 | 9 |
| | 12 | | 120 MB | 1081 of 1081 | 0 | 5 |
| | 8 | | 129 MB | 1081 of 1081 | 0 | 1 |
| 1920x1080 cut, 4.2 Mbit/s | 16 | 52 MB | 68 MB | 1057 of 1057 | 0 | 16 |
| | 12 | | 78 MB | 1057 of 1057 | 0 | 13 |
| | 8 | | 91 MB | 1057 of 1057 | 0 | 8 |

One run each, but the film with 12: a second one had 119 MB and 4 in hand. In hand are those decoded and not yet shown, in the log's lines every two seconds while it plays, so there may have been fewer in between. With 8 the film
came through with one left: nothing for anything heavier. The speed is as it was, 37.3 and 45.9 pictures a second (`hevcgpu.log`), and the nine clips are still
FFmpeg's to the bit, lists that had to grow among them.

No list of those films grows, so a build whose lists begin with 12 dwords a block (`grow-*.log`) had them grow as they play, from 1.1 to 2.5 MB in the film and 1.5 to
2.3 in the cut: all 1081 and 1057 shown, none late, 117 and 80 MB free at the lowest, and exact in the decoder's own check. Once a clip is closed the title has as
much memory free as after the one before it (`hevcgpu-final.log`). Eight screenshots of the film have no marks and no letters missing (`screens.txt`).

**Motion kept small** (2027-01-01, `results/2027-01-01-hevc-motion`). FFmpeg keeps each picture's motion, 12 bytes for every 4x4 samples, as long as
any thread may refer to the picture: 1.1 MB each at 1920x800, 1.5 at 1920x1080. The film had 10 of them at first and 20 after some seeks. Other
pictures read only the field at the top left of each 16x16 block, so that is copied out as each CTB is done (`store_col_mvf`, 70 KB a picture at
1920x800), and the whole table stays with the thread that decodes the picture, one a thread. This is in the decoder itself, so on the CPU too.

VideoApp on the devkit with the film, the lowest memory free: 129 MB, before 119, all 1081 frames shown, none late. Through 46 seeks, 2.5 s apart, it was
133 MB, before 120; part of that is the ADK player's, which now keeps its packets out of the heap. The speed is as it was, 37.4 and 46.1 pictures a
second (`hevcgpu.log`, all 7 checks pass). On the PC the pictures are as before in 48 runs, 5800 pictures of 15 test clips and 17 films, and
neither the address nor the thread sanitizer says anything.

## Files

- `results/2026-12-08-devkit/hevcbench-*.log`: the devkit's logs (baseline, steps 1-3, `-mc` and `-mc-newgcc` with
  the motion compensation), `micro.log`; `ffcheck-hevc-mc.log`.
- `results/2026-12-08-devkit/hevc-mc-prototype.diff`: the prototype.
- `gpu/hevc_*`, `tests/hevcgpu/`: Main 10 on the graphics chip, and its checks: `records_check.sh` and `gpu_check.sh` on the PC, `build.sh` for
  the console.
- `tests/hevcbench/`: the bench (`bench.c`, a profile window and the thread layouts) and the instruction timings
  (`micro.c`), built like `ffcheck` (`build.sh`).
