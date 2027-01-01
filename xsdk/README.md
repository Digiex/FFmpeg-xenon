# FFmpeg for the Xbox 360 (xsdk)

This branch, `xenon`, is FFmpeg's 9.1 release (tag `n9.1`, `74e4393595`) with what the Xbox 360 needs as commits on
it. It builds FFmpeg's libraries with [xsdk](https://github.com/xenosworks/xsdk)'s toolchain, for media playback in
Xbox 360 titles: the Xbox 360 ADK's apps, Silverdash among them. This folder holds the console's build of it, its
checks and their results.

The commits on `n9.1`:

| Commit | What |
|---|---|
| `avformat/network: build where getaddrinfo has no getnameinfo or TCP_MAXSEG` | xsdk's sockets have neither |
| `ppc: a xenon CPU, without the AltiVec code VMX128 can't run` | `--cpu=xenon` and `HAVE_VMX128` (below) |
| `avutil/random_seed, avformat/network: getentropy, and no clock() or pipe()` | xsdk's C library |
| `avutil/thread: on xsdk, spread new threads over the hardware threads` | see "Threads" below |
| `avutil/xsdk: the hardware threads FFmpeg's threads go on` | `av_xsdk_set_hardware_threads()` |
| `xsdk: ...` | this folder: the build script, the checks and their results |

## Building

In WSL (or Linux), with xsdk checked out and built at `~/xsdk` and its GCC at `~/xsdk-gcc`. Use the `adk` branch of
[jessenic/xsdk](https://github.com/jessenic/xsdk/tree/adk), as the ADK does:

```sh
git clone -b xenon https://github.com/Digiex/FFmpeg-xenon.git ~/build/ffmpeg-xenon
XSDK=~/xsdk ~/build/ffmpeg-xenon/xsdk/build_ffmpeg.sh    # ~/build/ffmpeg-xsdk
```

The out folder gets `lib/` (`libavformat.a`, `libavcodec.a`, `libswscale.a`, `libswresample.a`, `libavutil.a`, and
`libz.a` with zlib), `include/`, and `ffmpeg-xenon.commit`: the commit the libraries were built from (with `changed` on
a second line if the tree had changes not committed). A clean build takes about a minute on 16 cores.

What `build_ffmpeg.sh` sets:
- **The CPU:** `--arch=ppc --cpu=xenon`, which this branch adds to `configure`: `-mcpu=cell`, without `ldbrx` and VSX,
  which Xenon lacks (`configure`'s own `cell` turns `ldbrx` on, though the Cell's PPE lacks it too), and with
  `HAVE_VMX128` (below). Pointers are 32-bit (`ARCH_PPC64` is 0), the CPU big-endian (`HAVE_BIGENDIAN`).
- **Flags:** `-fno-pic -mstrict-align -fno-tree-vectorize -fno-tree-slp-vectorize`, as Skia's xsdk build has them:
  GCC's vectoriser reaches for the integer vector multiplies VMX128 lacks.
- **What's in it:** the playback set in `components.sh`, and nothing else (`--disable-everything`):
  - decoders: H.264, HEVC, MPEG-4 Part 2 (and H.263), MPEG-1/2, VP8, VP9, Windows Media Video 7/8/9 and VC-1 (with
    MS-MPEG-4 v1-v3), Sorenson H.263 (Flash video), Motion JPEG, Theora; AAC, MP3, MP2, AC-3, E-AC-3, Vorbis, Opus,
    FLAC, Windows Media Audio 1/2, Pro and Lossless, ALAC, DTS, MS and IMA ADPCM, PCM (s16/s24/s32/u8/f32, A-law,
    µ-law). AAC, MP3, MP2 and AC-3 come as both FFmpeg's float decoders and its fixed-point ones (`aac_fixed`, `mp3`,
    `mp2`, `ac3_fixed`);
  - demuxers: MP4/MOV, Matroska/WebM, AVI, ASF (WMV/WMA), xWMA, FLV, MPEG-TS, MPEG-PS, MPEG video, MP3, Ogg, WAV,
    AIFF, CAF, HLS playlists, and raw AAC, AC-3, E-AC-3, DTS, FLAC, H.264, HEVC and MPEG-4;
  - subtitles: SubRip, ASS/SSA, MP4's timed text, WebVTT and plain text, and the pictures of Blu-ray (PGS), DVD and DVB,
    in the containers above and in files of their own (.srt, .ass, .vtt, .sup, .idx with .sub);
  - parsers for each codec; the `file`, `http`, `tcp` and `crypto` (HLS's AES-128) protocols (below); libswscale and
    libswresample.
  - Not in it: RealMedia, and anything that needs TLS (`https://`, as xsdk has none to give FFmpeg).
- **Tables:** `--enable-hardcoded-tables`. Without it, the decoders fill their tables at run time with newlib's libm,
  whose results differ from glibc's in the last bit here and there, and AAC came out 1 sample in 94 frames off the PC.
  With it, the tables are computed on the PC at build time, and also cost no time or memory when a decoder opens.
- **The gate:** after building, the script checks every library for instructions VMX128 lacks (`vmule*`, `vmulo*`,
  `vmladduhm`, `vmsum*`, `vmhadd*`, `vmhraddshs`, `vsum*`) and fails if it finds one, as Skia's does.

`FFMPEG_ALTIVEC=0` builds without FFmpeg's AltiVec code (`--disable-altivec`). The checks don't need that build: the
default one turns AltiVec off at run time too (`av_force_cpu_flags(0)` while a decoder opens).

### Licence

LGPL 2.1 or later only. `build_ffmpeg.sh` passes no `--enable-gpl`, `--enable-nonfree` or `--enable-version3`, and
links one external library, zlib (its own permissive licence, which asks for nothing in a binary; no others, with
`--disable-autodetect`). Configure's summary says `License: LGPL version 2.1 or later`.

zlib is for Matroska's subtitle tracks, which many files have compressed, and MOV's compressed headers.
`build_ffmpeg.sh` builds it from its source in `ZLIB_SRC` (default `~/build/zlib-1.3.1`, unpacked from
https://zlib.net) into the out folder as `lib/libz.a`, which a title links with the rest; without that folder it says so
and builds FFmpeg without it.

A title or DLL links these libraries statically, so it carries the LGPL's obligations for a "work that uses the
Library" combined with it (LGPL 2.1, section 6). Whoever distributes a title built with them must:
- say that the title uses FFmpeg under the LGPL 2.1 or later, and ship the licence's text (`COPYING.LGPLv2.1`) with the
  title, for example in its folder and its about page;
- give FFmpeg's source as built: this branch at the commit in `ffmpeg-xenon.commit`, with these scripts, or a written
  offer of it valid three years (a link to this repository at that commit is the usual way);
- let users run the title with a changed FFmpeg: either ship the title's own object files (or its source) and how to
  link them, so that a rebuilt `lib*.a` can go into a new XEX, or have FFmpeg in a DLL of its own that the title
  loads at run time and a user can replace (section 6(b)). The ADK does the latter (see "Using it from the ADK");
- not forbid, in the title's own terms, changing it for one's own use or reverse engineering it to debug such changes.

None of this asks for the title's own source.

## AltiVec on Xenon: what runs

Xenon's VMX128 runs AltiVec, but lacks its integer vector multiplies and sums. FFmpeg's PowerPC code uses them a
lot: `vec_mladd` (`vmladduhm`), `vec_msum`, `vec_mule`/`vec_mulo` and `vec_mradds` (`vmhraddshs`). On the console they
are illegal instructions; Xenia may well run them, so only the gate catches them. `HAVE_VMX128` keeps every function
that uses them out of the build, so FFmpeg's C code runs there instead:

| Library | AltiVec that stays | AltiVec kept out (C instead) |
|---|---|---|
| libavcodec | H.264 IDCTs (4x4, 8x8, DC) and luma loop filter; hpeldsp (MPEG-1/2/4 half-pel MC, with VMX128 versions of those AltiVec leaves to C); blockdsp; videodsp; VP8 full-pel copy; VC-1 ("VC-1" below); MPEG audio (MP2/MP3) and Vorbis DSP | H.264 chroma MC, qpel (luma MC) and weighted prediction; the HEVC 4x4 IDCT; the MPEG IDCT (VMX128 instead: "Bitstreams and inverse DCTs" below); MPEG-4 GMC; H.263 dequantisation; the VP3/Theora IDCT; me_cmp (an encoder's) |
| libavutil | float_dsp (AAC, AC-3, Opus, Vorbis) | |
| libswscale | float writers, yuv2yuv | the horizontal scaler, `yuv2planeX`, the packed RGB writers, UYVY to RGB32 |

HEVC, VP9 and libswresample have no AltiVec code in FFmpeg at all; VP8's and VP9's VMX128 and some of HEVC's are
this branch's own ("Every decoder on the devkit" below).

## VC-1

FFmpeg decodes VC-1 and WMV 9 on one thread, and has AltiVec for little more than the inverse transforms. On the
console that gave 10 frames a second of a 1080p Advanced profile film at about 10 Mbit/s. Two changes of this branch
make it 51:

- **Frame threading** (`vc1dec.c`, `vc1_block.c`, `vc1_mc.c`). Each frame reports its rows once they're final, after
  the loop filter and overlap smoothing, and motion compensation waits for the rows it reads. Interlaced pictures wait
  for the whole reference.
- **VMX128** (`ppc/vc1dsp_vmx128.c`, `ppc/hpeldsp_altivec.c`): the quarter-pel luma and the rounding-down chroma motion
  compensation, the loop filter and the inverse transforms, with shifts and adds for the multiplies. The transforms
  compute in halfwords; a block with a coefficient over 710, which could overflow them, goes to the AltiVec ones, in
  words.

On the devkit (2026-12-16, `tests/codecbench`, 240 frames, frames a second):

| | 1 thread | 6 threads | 6 threads, no loop filter |
|---|---|---|---|
| before | 10.0 | 10.0 | |
| frame threading | 10.0 | 33.3 | 42.9 |
| and VMX128 | 17.0 | 51.4 | 73.4 |

Malloc's peak went from 13 MB on one thread to 47 MB on six.

What's left is spread out: motion compensation waiting for memory (prefetching the references, or fewer instructions
for chroma, gained nothing to 1%), reading the coefficients, the transforms and the loop filter.

Checked on the devkit: `tests/vc1check` runs 114 functions on random blocks and finds none that differs from C; and
`tests/ffcheck` decodes that film's 240 frames and four clips of Windows' own encoder (WMV 9 and VC-1, at 720p and 352
lines, I and P pictures) as the PC does, with one thread and six, in C and with AltiVec. On the PC, ThreadSanitizer
finds no race. None of the clips has intensity compensation or overlap smoothing, so a build
for the PC with both forced on decoded them: the same frames with 1, 2, 3, 6 and 16 threads. Four interlaced clips
(interlaced frames, and fields; P and B pictures) decode on the PC with frame threads to the same frames as on one
thread; on the console they are slow ("Every decoder on the devkit" below). What a damaged
frame decodes to isn't repeatable: the cut-off last frame of a file came out differently from run to run, on one
thread too.

## Bitstreams and inverse DCTs (2026-12-30)

Four changes to what the decoders' C spent on the integer unit, together 0 to 70% faster on the devkit. All decode as
before in Xenia and on the PC: `tests/ffcheck`'s clips, 16 unusual H.264 and HEVC streams (PCM macroblocks, MBAFF, field pictures, 4:2:2, 4:4:4,
lossless, small slices) and WMV 8, WMV 9 and VC-1 ones in Xenia against the PC, and `tests/checkasm`.

- **Unaligned integers** (`libavutil/ppc/intreadwrite.h`): one load each. The build's `-mstrict-align` made them four or
  eight byte loads with shifts and ors, once for nearly every code read from a stream, in every codec.
- **CABAC** (`cabac.h`, `cabac_functions.h`, `CABAC_WINDOW`), for H.264 and HEVC: the stream in a 64-bit window, one table
  entry a bin, and no shift by a register but for an LPS. HEVC's residual decoding reads its bins inline from a local
  context, as H.264's does: before, each bin's range and offset were stored and loaded right back.
  `tests/cabaccheck/build.sh` runs it beside FFmpeg's on the PC, and `HOST_CFLAGS=-DCABAC_WINDOW=1 tests/build_host.sh`
  builds the PC's decoders with it.
- **Inverse DCTs** (`ppc/idctdsp_vmx128.c`): those of MPEG-1, 2 and 4, Motion JPEG and WMV 7 and 8, and Xvid's, to the
  bit. VMX128 multiplies only floats, which hold the sums of products exactly once each weight is split in two. WMV 8's
  quarter-pel motion (`ppc/wmv2_mspel_vmx128.c`) comes with them. `tests/idctcheck` compares the DCTs with C, with
  coefficients up to 4096, and the motion with a plain version that agrees with `wmv2dec.c`'s on the PC. No clip here
  uses that motion: FFmpeg's own WMV 8 encoder never turns it on.
- **VC-1's coefficients** (`vc1_block.c`): the run, the value with its sign, and whether it's the last from one table
  entry for codes of up to 9 bits.

**On the devkit** (`tests/codecbench`, 1080p, the same clips over `ceb0e1e9c8`'s libraries and these, frames a second;
logs in `results/2026-12-30-devkit`):

| Clip | 1 thread, before | after | 6 threads, before | after | |
|---|---|---|---|---|---|
| WMV 8 | 26.6 | 45.3 | has no threading | | +70% |
| MPEG-4 | 32.4 | 36.1 | 82.3 | 98.5 | +20% |
| MPEG-2 | 39.7 | 42.7 | 82.4 | 91.2 | +11% |
| HEVC | 10.3 | 10.8 | 31.3 | 33.2 | +6% |
| HEVC, a film | 12.6 | 12.7 | 33.5 | 33.8 | +1% |
| H.264, a film | 10.2 | 10.8 | 31.5 | 33.3 | +6% |
| H.264 | 11.5 | 11.8 | 36.0 | 36.7 | +2% |
| VC-1 | 16.9 | 17.7 | 53.1 | 55.1 | +4% |
| VP9 | 16.6 | 16.6 | 49.4 | 49.3 | 0 |

- **Whole clips decode as on the PC there too** (`tests/ffcheck`, 63 clips, on one thread and six): 377 checks passed and
  one failed. That one is a VC-1 clip's cut-off last frame on six threads, which came out the same over `ceb0e1e9c8`'s
  libraries there (`ffcheck-vc1-before.log`, the same MD5; "VC-1", above). `ffcheck-streams.log` leaves out FFmpeg's warnings about many slices,
  and lost two of its 112 passes' lines when the log filled up.
- The speeds are for all four changes together; none was measured alone.
- One run each, so differences of 1 to 2% may be noise. The last column is 6 threads', WMV 8's 1.
- `tests/idctcheck` passed all 9 checks there. A full DCT took 1418 to 2324 ns in C and 676 to 805 ns in VMX128.
- `micro.xex`, cycles each: a shift by a register 16, a record form (`andi.`) 14, an unaligned `lwz` 2.4 but **56 where it
  crosses 32 bytes**, against 1.6 for an add and a shift by a constant.

The first two and the last follow ideas of [GOffrier-DEV's FFmpeg for the Xbox 360](https://github.com/GOffrier-DEV/FFmpeg);
the code is this branch's own, since theirs is GPL. Theirs also decodes H.264, and VC-1 above 720p, on the graphics chip, which
is where most of its lead at 1080p comes from.

## Decoding on the graphics chip: what it would take (2026-12-30)

GOffrier-DEV's fork has the CPU read the stream into lists, and vertex shaders do the rest, writing to memory (memory
export) for each point drawn. `gpu/` now does that for H.264 ("Whole pictures", below) and HEVC of up to 12 bits (HEVC.md), and the ADK's player uses both.
`tests/memexport` asked whether it can, without its code, and
`tests/mcgpu` did one step of H.264 that way ("Motion compensation", below):

- **Writing works from xsdk.** Hand-assembled shaders wrote every word right on the devkit: 324 million vertices a second writing
  4 elements of 4 bytes each, 5.2 GB/s, so a 1080p frame's 3.1 MB in 0.6 ms. That's the ceiling for writing alone; no
  decoding was timed.
- **The shader's `alloc` seems to count the groups of 4 elements a vertex writes in.** With 1 for 3 or 5 vectors that
  cross groups, elements were lost without an error; with 2 every word was right. Xenia writes them all, so only the console shows it.
- **Flush before the CPU reads:** at the fence the last words may still be in the GPU's cache. The flush of a resolve works;
  `EVENT_WRITE_SHD` with `CACHE_FLUSH_TS` hangs the GPU.
- **Exports of 16-bit integers** are right too (`tests/h264gpu`, below).

**H.264's residual** (`gpu/`, `tests/h264gpu`): the first stage of a decoder that leaves the samples to the GPU. `h264_records.h`
is what the processor hands on for a picture and `h264_lists.h` turns it into the shaders' lists; `h264_residual.py` has the
shaders, 12 of them, which scale the levels and do the inverse transforms. `compute.py` compiles them, and is there for
the stages to come, HEVC's too. The records, lists and residual shaders come from
https://github.com/GOffrier-DEV/FFmpeg (d53f852), whose author allowed their use here under the LGPL 2.1 or later on
2026-12-30. The shaders were rewritten for this compiler, with rows of samples where theirs have columns.

The coefficients are random and no stream is decoded. All 8 checks on the devkit gave what the standard's arithmetic does,
to the bit (`results/2026-12-30-devkit/h264gpu.log`), for 1920x1088 with every kind of transform and with scaling lists:

| A frame with | GPU | CPU, writing the lists |
|---|---|---|
| a tenth of the blocks coded | 0.6 ms | 15.1 ms |
| half the blocks | 1.9 ms | 15.5 ms |
| every block, 4x4 | 2.3 ms | 18.1 ms |
| every block, 8x8 | 3.3 ms | 13.9 ms |

The lists are the whole decoder's, for every stage below (before the filter's and the intra stages' were added they took 7 to 9 ms; how
much of the difference is theirs hasn't been measured); they are written on one thread and could be spread over four pieces.

**A barrier costs 6 to 10 us:** 500 small draws took 1.4 ms, and 4.5 ms with a flush after each, whether of 4 KB or
6 MB. Intra prediction goes by levels, each after the last, with a barrier each.

**Whole pictures** (`gpu/h264_gpu.c`, `tests/h264gpu` with clips): everything after H.264's bitstream runs on the GPU: residual,
prediction from other pictures with weights, intra prediction, loop filter, and the finished frame with its borders. FFmpeg's
own parser fills the records (`libavcodec/h264_recorder.c`), when a program sets an `H264Recorder` as `hwaccel_context`;
other programs decode as before. The records, lists and shaders come from GOffrier-DEV's fork, as above.

The test runs three decoders side by side: the parser with the GPU, FFmpeg without the loop filter, and FFmpeg. Each picture
is predicted from FFmpeg's own references, so an error can't carry over; with `chain` before a clip's name in the test's
`list.txt`, from the GPU's own. On the devkit every picture matched FFmpeg to the bit, before
the filter and after it, both ways (`results/2026-12-30-devkit/h264gpu-chain.log`): 40 of a 1080p film, and 24 of each of
`make_clips.sh`'s clips (6 of `pcm`).

| 1080p film, 10 Mbit/s, average a picture | At first | Now (`h264gpu-play-six-passes.log`) |
|---|---|---|
| residual | 0.7 ms | 0.5 ms |
| prediction, from its own pictures | 12.4 ms | 8.4 ms |
| intra | 1.6 ms | 1.5 ms |
| the filter's strengths | 2.0 ms | 2.0 ms |
| loop filter | 14.0 ms | 6.5 ms |
| into the frame, and borders | 2.5 ms | 2.0 ms |
| **the GPU in all** | **33.2 ms** | **20.8 ms** |
| the CPU: bitstream into records, one thread (300 pictures) | 41.9 ms, 113.4 at most | |
| the CPU: lists, one thread | 17.5 ms | 17.3 ms |

What made the difference is fetching several dwords at once, and a loop filter that goes through memory in order (both below).

**Several pictures at once** (`gpu/h264_queue.c`): FFmpeg's frame threads parse, a thread of the queue's makes the lists and hands them
to the GPU in decoding order, two pictures ahead at most, and the frames FFmpeg gives back lie in the GPU's memory, whole once
`h264_queue_wait` has returned. The recorder's records don't depend on the number of threads: `records_check.sh` compares them on the
PC, one thread against four and six, for every clip and 300 pictures of the film, and under the thread sanitizer, whose only
finding was FFmpeg's own (`gray`, which every slice sets again). On the devkit every clip's frames are FFmpeg's to the bit that way (`verify` before a
clip's name in `list.txt`; `h264gpu-verify.log`), raw macroblocks included. How fast it goes (`play`; `h264gpu-play.log`), 300 pictures, times a picture:

| 1080p | FFmpeg's threads | Pictures a second | Bitstream alone | Lists | GPU | FFmpeg without the GPU |
|---|---|---|---|---|---|---|
| film, 10 Mbit/s | 4 | 33.5 | 20.0 ms | 24.6 ms | 21.4 ms | 51.1 ms |
| | 5 | 37.0 | 15.5 ms | 23.6 ms | 21.7 ms | 41.6 ms |
| the same at 25 Mbit/s | 5 | 30.4 | 23.5 ms | 23.2 ms | 24.5 ms | 39.7 ms |

These are `h264gpu-play-six-passes.log`'s; `h264gpu-play.log` has the first ones, 28.7, 28.9 and 25.4 pictures a second, and
`h264gpu-play-together.log` those with fetches together, 31.7, 32.9 and 28.1. Now the lists, made by one thread, take as long as the GPU.
With all five threads busy FFmpeg alone comes to 24 pictures a second, a film's rate with nothing to spare. The logs' "idle"
counts the runs before it too, when the queue had nothing to do.

**In a player** (2026-12-31): the queue is a library now, and pictures' coefficients share memory in chunks. With five threads the film ran
at 37.0 pictures a second and the 25 Mbit/s cut at 26.9 (`2026-12-31-devkit/h264gpu-player.log`). Pictures parsed ahead may since
take more of the chunks, and it is 36.5 and 29.9 (`h264gpu-player-chunks.log`); FFmpeg's threads still wait 5.2 ms a picture for
chunks at 25 Mbit/s, and use all 282 of them. The ADK's VideoApp played 40 seconds of each at 24 frames a second, with the interface drawn
beside it: at 10 Mbit/s every frame in time; at 25, 958 of 960 shown, 2 late, with the loop filter left out twice for some
seconds to catch up (`videoapp-10mbit.log`, `videoapp-25mbit.log`).

**2027-01-01:** the recorder looked at coefficients one by one and copied each cell twice through the stack; it goes by 64 bits now, straight
to the cells. The bitstream alone takes 22.3 ms a picture at 25 Mbit/s, not 24.5, and 14.9 at 10, not 15.8: 31.0 and 37.1 pictures a second, before
29.4 and 36.5 (`2027-01-01-devkit/h264gpu-play.log`, `-play-before.log`). All 14 clips are FFmpeg's to the bit (`h264gpu-verify.log`), and
VideoApp showed all 960 pictures at 25 Mbit/s, none late (`videoapp-25mbit.log`).

**The loop filter goes over the whole picture six times**, in place (`h264_filter.py` says why that gives what the standard's order
gives; the idea is that of GOffrier-DEV's `gpu/fast`). Before, it went by diagonals of macroblocks, x + y, 374 passes at 1080p, 14.0 ms.
Waiting wasn't what cost: the same work in two passes, with wrong pictures, still took 10.7 ms with the macroblocks by diagonals, but
3.3 ms with them row by row, as they lie in memory (`h264gpu-filter-order.log`). On the devkit every clip is exact with the six
passes (`h264gpu-verify-six-passes.log`).

**What a vertex costs** (`tests/gpucost`, `gpucost.log`; 32768 points a draw, on the devkit):

| | Time |
|---|---|
| An arithmetic instruction | 0.04 ns; twice that in a shader with more than half of the vertex shaders' registers, 32 with xsdk's share |
| Four elements of four bytes written | 3.1 ns, 3.6 with eight such writes |
| A fetch next to the last | 1.0 ns |
| A fetch from anywhere in 1 MB | 24 ns, though the vertex's next fetch takes the following dword of the same 32 bytes |
| 32 bytes read, one line after another | 6.5 ns with the shader's rest |
| the same, 256 bytes, 2 KB, 32 KB apart | 20, 39, 63 ns |
| 16 bytes written, one after another | 3.1 ns |
| the same, 256 bytes, 2 KB, 4 KB apart | 6, 13, 25 ns |
| A draw of 16 points | 0.2 us, 1.9 with a flush after it; 1.5 and 9.8 with 512 instructions |

So memory decides: how many reads there are, whatever their size, and how far apart they and the writes lie (`gpucost-order.log`). `compute.py` fetches dwords from one address together, up to four with a full fetch
and mini fetches after it: a miss then costs 25 ns for the four and not 96. **The console forgets the address after four fetches of
a block:** a fifth, a mini one, brings something else (`gpucost-encodings.log`). Xenia has it right.

**A cheaper barrier gains little:** six variants on the same pictures (`h264gpu-barriers.log`) were within 0.4 ms a frame of each
other. Flushing 4 KB instead of the whole buffer gave wrong pictures, so the range matters.

- **An address register has to last until the fetch is done,** whichever instruction reads it last. A shader that wrote over a
  fetch's address register before the next `serialize` now and then read the wrong element on the console: a few samples a picture, a
  level or two off; later HEVC's shaders gave 300 of a picture's 532 blocks of a kind wrong, and the GPU hung (HEVC.md). `compute.py` keeps such registers until then
  and checks what it made; until 2026-12-31 it missed them where another instruction read the register after the fetch, in one of
  H.264's 571 shaders (`luma1_130`). Made anew, H.264's pass as before (`2026-12-31-devkit/h264gpu-after-hevc.log`: 14 checks, 29.2
  and 36.6 pictures a second). Xenia fetches at once and never showed it.
- **Wait for idle before the flush too.** Without `WAIT_UNTIL` before `CACHE_FLUSH`, the last shaders' writes were missing from the
  next pass: 11 of 12 intra pictures wrong. More waiting, a second flush or draws in between made no difference.
- **Not decoded:** fields and MBAFF, more than 8 bits, 4:2:2 and 4:4:4, lossless macroblocks, and damaged streams. The
  recorder refuses the first four. Slices with different picture parameters in one picture, and gaps in frame numbers, aren't handled.
- **Not every shader has run.** In the clips' run on the devkit every luma shader for blocks of 8x8 did; for blocks below that,
  20 of the 64 plain ones and all 64 that average two pictures didn't: x264 writes no such blocks in B pictures.
- **Prediction from the GPU's own pictures takes longer** than from copies of FFmpeg's, 12.4 ms for 11.2 in the film and up to 4.8 for 1.5
  in the small clips. Why isn't known yet.
- **Vectors far outside the picture** are limited to what its borders cover. `far_vectors.c` checks on the PC that the same
  samples are read, 52.8 million cases; no clip goes that far.
- **Build `h264_gpu.c` with `-mstrict-align`.** The lists lie in uncached memory, where GCC's joined stores stopped the console with
  an alignment fault. Xenia runs them.

**Motion compensation** (`tests/mcgpu`): H.264's luma prediction for a whole 1080p frame, all 16 quarter-pel positions, in
64 vertex shaders of this branch's own. Each point drawn is a 4x4 block. The vectors are random and the reference is made
up: no stream is decoded. On the devkit all 9 checks matched `libavcodec/h264qpel` to the bit, one of them a frame
predicted from another the GPU had written just before, in one submission. The vertex cache is invalidated between the two.

| A 1920x1088 frame of | GPU | CPU, writing the lists | FFmpeg's functions, one thread |
|---|---|---|---|
| 16x16 blocks, any vector | 6.6 ms | 0.7 ms | 14.0 ms |
| 8x8 blocks, any vector | 6.8 ms | 3.0 ms | 16.7 ms |
| 4x4 blocks, any vector | 11.8 ms | 14.4 ms | 51.7 ms |
| 16x16, whole pixels | 6.0 ms | 0.8 ms | 3.1 ms |
| 16x16, a quarter and a half | 6.7 ms | 0.7 ms | 19.5 ms |

The time barely depends on the filter, so the arithmetic isn't what limits it; the four exports a point makes may be.
Whole pixels are quicker on the CPU.

**Beside the interface** (`tests/mcgpu/ui_host.sh`): the same prediction before each present, in the ADK's AvaloniaBench
on the devkit, on the thread that draws (`ui-mc-*.log`):

| Scene | Frames a second without | with | Predictions a second |
|---|---|---|---|
| a card fading | 57.6 | 56.9 | 57 |
| the cover grid scrolling | 48.4 | 47.7 | 16 |
| the hub's sections sliding | 56.0 | 55.9 | 23 |

(A pass that changes nothing presents nothing, so fewer predictions ran in the last two.) A second pair of runs lost the
same 0.6 to 0.7 in the first two and 0.1 in the hub.

- The prediction took 6.5 to 6.6 ms of GPU time a frame, 7.0 at most, and came out right each time it was checked.
- The interface's own pictures, each scene's last frame, were the same with it and without but for the digits of the frame
  counter, in the runs with Skia's shaders already compiled. (`fade` and `grid` move, so runs that stopped at another moment
  say nothing there.) In the first runs, while shaders compiled, the counter's half-transparent panel came out one or two levels
  of 255 different in some scenes, only with the prediction. Both shades turn up without it as well, in different scenes. The
  cause wasn't found.
- **What this leaves out:** the lists were written once, at the start; 16x16 blocks only; no decoder was running, and
  nothing showed the predicted frame.

**Less memory** (2027-01-01, `results/2027-01-01-h264-memory`). What the lists and the records have at first is a little more than films use, and it
grows when a picture needs more. 19 films from 0.8 to 25.6 Mbit/s, most at 1080p, and a few test clips, by the macroblock:

| | Set aside before | Most a film's picture used | Now at first |
|---|---|---|---|
| 4x4 blocks with many coefficients, words | 48 | 33 | 36 |
| Luma vectors, words | 80 | 16 | 20 |
| Chroma vectors, words | 120 | 24 | 28 |
| Macroblocks with vectors below 8x8 | all | 15% | one in 8 |
| Slices a picture | 256 | 8 | 16 |

The other lists have room for the worst picture, as films come near it. At 1080p each of the two works' lists have 5.1 MB, not 10.3. VideoApp on the
devkit with the 25 Mbit/s film: 113 MB free at the lowest, 88 before, all 960 frames shown, none late. The speed is as it was, 37.2 and 29.6 pictures a second
(`h264gpu.log`).

`jx_build` returns `JX_FULL` before it writes past a list, and the queue's thread gives the lists more memory and builds them again; the recorder asks
with `grow` for more slices or vectors. No list of those films grows, so `-DJX_SMALL_START` begins with next to nothing: `lists_check.c`,
which `records_check.sh` runs on the PC, compares every list built that way with one that had room for everything, and a build like it on the devkit
was FFmpeg's to the bit in all 15 clips, with lists that grew up to 10 times (`grow-h264gpu.log`), and showed the film's 960 frames, none late
(`grow-player-film.log`).

`H264Queue` changes its size with such changes: compile whatever holds one again, or it has too little memory for it.

**In a player** (`lib/libh264gpu.a`, which `build_ffmpeg.sh` makes, with its headers in `include/xsdk/gpu`): the ADK's
`native/media` is the example. What a player has to know:

- **One command stream.** Whatever writes to it does so under one lock: the queue takes `options.lock` around each picture's commands,
  and a title's own drawing has to take the same. Opening the decoder writes no commands (it did at first, and that raced
  with an interface being drawn). The decoder draws with a write mask of zero, so nothing the interface keeps in eDRAM changes;
  every other register it sets has to be set again by who draws next, as vulkan4xenon does at each submission. It doesn't touch how
  the chip's registers are shared, which spoils the title's drawing even when put back (HEVC.md, "Registers are left alone").
- **Frames are textures.** Each plane with its borders starts at a multiple of 4 KB (`H264_GPU_PLANE`), its rows a multiple of
  256 bytes apart (`H264_GPU_ROW`): linear 8-bit textures as they lie. A frame let go is written again only by commands after
  those that drew it, so it's enough that these are in the stream by then.
- **Closing** with frames still shown is fine: they stay until each is let go, and `options.closed` says when the last has gone.
- **Falling back:** `h264_queue_refused` says when a stream isn't for the GPU, or there isn't the memory. A damaged picture isn't a
  reason: `h264_queue_wait` gives its error, and the next ones go on.
- **Coefficients share memory.** The pictures being parsed take theirs from one pool in blocks as they go, instead of each having room for
  the largest possible.

**What's missing:** in H.264 fields and MBAFF. HEVC up to 12 bits has its passes on the same compiler and barriers, but nothing plays with them
yet: HEVC.md.

## The checks

`tests/` holds a test title and what it needs:

1. `make_samples.sh` encodes the clips with the PC's ffmpeg (a full build: libx264, libx265, libvpx, libmp3lame,
   libvorbis, libopus): a 2-second Mandelbrot zoom (detail and motion everywhere) at 30 fps in each video codec at 480p
   (854x480, 1.5 Mb/s), 720p (3 Mb/s) and 1080p (6 Mb/s), the 480p ones with audio, and 10 seconds of tones and noise in
   each audio codec. H.264 is High profile with CABAC and B-frames in MP4, HEVC Main in Matroska, MPEG-4 ASP with
   B-frames in AVI, MPEG-2 in MPEG-PS (480p) and MPEG-TS, VP8 and VP9 in WebM; AAC in MP4, MP3, AC-3 in MPEG-PS, E-AC-3
   in Matroska, Vorbis in Ogg, Opus, FLAC and WAV.
2. `build_host.sh` builds this tree for the PC, C code only (no x86 assembly), as the reference.
3. `build_check.sh` decodes every clip on the PC with `ffcheck_host` (`ffcheck/host.c`), which writes each clip's
   `.ref` (frame count and MD5s, frame by frame for video) and, for audio, its samples (`.pcm`); checks the `.ref`'s
   video frames against the PC's `ffmpeg -f framemd5` of the same clip (`framemd5_check.sh`: all 18 match); and builds
   the title, `ffcheck.xex` (`ffcheck/title.c`). Both halves decode with the same code, `ffcheck/check.c`.
4. `run_xenia.ps1` runs the stage folder in xenia-edge (`--writable_code_segments`, `--unattended`, a storage root of
   its own). On a devkit (XBDM), rename `ffcheck.xex` to `default.xex`, convert it with `xextool -r a -m d`, send the
   folder to `HDD:\XSDK\ffcheck\` and start it with `magicboot`; the log is `default.log` beside it.

```sh
PC_FFMPEG=/mnt/c/.../ffmpeg.exe xsdk/tests/make_samples.sh     # ~/build/ffcheck/samples
xsdk/tests/build_host.sh                                       # ~/build/ffmpeg-host
XSDK=~/xsdk xsdk/tests/build_check.sh                          # ~/build/ffcheck/stage
```

The title demuxes each clip into memory first, so only decoding is timed (`avcodec_send_packet` and
`avcodec_receive_frame`). For each video clip it decodes four times with frame MD5s, as C or AltiVec and with 1 or 6
threads (frame and slice threading, `thread_count` set, not guessed), and compares each with the PC's; it converts the
first frame to BGRA with libswscale and compares that too. Then it decodes four times more without the MD5s, timed.
Audio is decoded with the fixed-point decoders where FFmpeg has them, and converted to interleaved s16 with
libswresample; the samples are compared one by one with the PC's. The float decoders (Vorbis, Opus, E-AC-3) may round
differently on PowerPC (fused multiply-adds, another libm), so they pass within 2 (of 32768) of the PC's samples; the
rest must match exactly. `ffcheck.txt` beside the XEX picks clips and passes (its header says how). The log is
`ffcheck.log` beside the XEX.

### Results

**At `042aa689a6`, 2026-12-31**, with H.264's and HEVC's recorders in the decoders and none in use: all 476 checks pass in Xenia
(`results/2026-12-31-xenia/ffcheck-release.log`), and on the devkit nine 1080p clips decode as fast as at f9e14b5ecc, before the
recorders, within 0.4 frames a second for H.264 and HEVC (`results/2026-12-31-devkit/codecbench-release.log`, `2026-12-30-devkit/benchnew.log`).

**Xenia (xenia-edge `c48460b4b`), 2026-12-08:** 225 checks passed, none failed (`results/2026-12-08-xenia/ffcheck.log`).
- Every video clip, all 18, decodes bit-exactly as on the PC, frame by frame, in all four ways (C or AltiVec, 1 or 6
  threads), and libswscale's BGRA conversion of its first frame matches the PC's with and without AltiVec.
- Audio: AAC, MP3, MP2 and AC-3 (fixed-point decoders), E-AC-3, Vorbis, FLAC and PCM are bit-exact. Opus is within
  1 of the PC's samples: 323 of 960,000 samples differ by 1 (63 of 192,000 in the 480p VP9 clip's track).
- A clip demuxed over HTTP (`http://127.0.0.1:8000/vp9_480.webm`, the PC's `python -m http.server`) gives the same
  161 packets, byte for byte, as the file.
- The table below and those results are from a build of `79cbf18` with the thread placement not yet committed. The
  libraries rebuilt at `2728a6e` (this branch with this README) pass the same 224 decode checks again, without the HTTP
  check or the timed runs (`results/2026-12-08-xenia/ffcheck-verify-2728a6e.log`).
  So do the libraries at `b0ab7ae`, with `av_xsdk_set_hardware_threads` (`ffcheck-verify-b0ab7ae.log`).
- With the Windows Media set and the other formats added (WMV 8 at 480p, 720p and 1080p with WMA 2; MS-MPEG-4 v3 with
  MS ADPCM, FLV with AAC, Motion JPEG with PCM, Theora with Vorbis at 480p; WMA, ALAC, DTS, AIFF and IMA ADPCM), 38
  clips: 324 checks passed, none failed (`ffcheck-verify-formats.log`). Every new video clip decodes bit-exactly as
  on the PC, and ALAC, DTS, AIFF and the ADPCMs are bit-exact; WMA 2 is bit-exact in C and within 1 with AltiVec (91
  samples). FFmpeg has no WMV 9, VC-1 or WMA Pro encoder, so this set has no clip of them (for VC-1 and WMV 9 see "VC-1" above). WMV 7/8
  and MS-MPEG-4 have no frame or slice threading in FFmpeg: they decode on one thread whatever `thread_count` says.

Xenia's results are not evidence of the console's speed, or of its correctness either: Xenia runs AltiVec on the PC's
SSE, may run instructions the console lacks, and runs each thread on a PC core of its own. They show that the code
decodes correctly through the console's compiler, endianness and threads, and they rank the decoders against each
other. The table is Xenia's, for that:

| clip | decoder | size | frames | C, 1 thread | AltiVec, 1 thread | C, 6 threads | AltiVec, 6 threads | MB, 1 thread | MB, 6 threads |
|---|---|---|---|---|---|---|---|---|---|
| h264_480.mp4 | h264 | 854x480 | 60 | 121.2 | 116.5 | 449.1 | 469.3 | 5 | 13 |
| hevc_480.mkv | hevc | 854x480 | 60 | 67.0 | 65.8 | 203.8 | 205.5 | 6 | 15 |
| mpeg4_480.avi | mpeg4 | 854x480 | 60 | 590.4 | 539.4 | 1478.1 | 1526.0 | 3 | 10 |
| mpeg2_480.mpg | mpeg2video | 854x480 | 60 | 732.4 | 721.1 | 1878.7 | 1863.4 | 2 | 2 |
| vp8_480.webm | vp8 | 854x480 | 60 | 94.4 | 99.7 | 395.8 | 394.8 | 2 | 6 |
| vp9_480.webm | vp9 | 854x480 | 60 | 71.7 | 72.1 | 185.0 | 187.2 | 3 | 7 |
| h264_720.mp4 | h264 | 1280x720 | 60 | 55.5 | 55.0 | 218.5 | 226.2 | 10 | 26 |
| hevc_720.mkv | hevc | 1280x720 | 60 | 32.2 | 31.9 | 120.3 | 119.5 | 13 | 32 |
| mpeg4_720.avi | mpeg4 | 1280x720 | 60 | 249.6 | 265.5 | 759.4 | 752.1 | 6 | 21 |
| mpeg2_720.ts | mpeg2video | 1280x720 | 60 | 325.1 | 326.4 | 1181.9 | 956.8 | 4 | 4 |
| vp8_720.webm | vp8 | 1280x720 | 60 | 48.9 | 48.6 | 202.3 | 206.7 | 5 | 12 |
| vp9_720.webm | vp9 | 1280x720 | 60 | 35.9 | 36.6 | 128.8 | 128.2 | 6 | 14 |
| h264_1080.mp4 | h264 | 1920x1080 | 60 | 25.5 | 25.3 | 104.9 | 106.1 | 22 | 54 |
| hevc_1080.mkv | hevc | 1920x1080 | 60 | 15.2 | 15.2 | 62.6 | 60.9 | 29 | 71 |
| mpeg4_1080.avi | mpeg4 | 1920x1080 | 60 | 115.9 | 118.6 | 346.7 | 353.3 | 13 | 44 |
| mpeg2_1080.ts | mpeg2video | 1920x1080 | 60 | 154.1 | 145.8 | 436.6 | 440.9 | 9 | 9 |
| vp8_1080.webm | vp8 | 1920x1080 | 60 | 29.4 | 29.6 | 118.2 | 121.0 | 12 | 27 |
| vp9_1080.webm | vp9 | 1920x1080 | 60 | 20.8 | 20.4 | 81.9 | 80.3 | 13 | 31 |

Video in frames a second; MB is malloc's peak while decoding, in use in its heap plus the blocks it mapped (Xenia's
kernel page counts don't move, so the title's kernel figure only means something on the console). Audio, decoded by
FFmpeg's default (float) decoders in the timed runs, ran 110 to 570 times real time with 1 thread (FLAC fastest, Opus
slowest) and under 1 MB. libswscale's YUV to BGRA took 5-6 ms a 480p frame, 11-12 ms at 720p and 21-28 ms at 1080p,
AltiVec or not, in Xenia.

What the table says, Xenia's numbers being what they are:
- **Threads:** 6 threads decode 2.5 to 4.1 times faster than 1: H.264 and VP8 about 4 times at every size, HEVC and VP9
  from 3 times at 480p to 4 at 1080p, MPEG-4 2.5 to 3 times, MPEG-2 (slice threading) 2.6 to 3.6 times. Before this branch placed FFmpeg's threads (`libavutil/thread.h`), they all ran on the creator's
  hardware thread, and 6 threads were no faster than 1 (`results/2026-12-08-xenia/ffcheck-unplaced.log`).
- **AltiVec:** no difference in Xenia, which translates it to SSE as it translates scalar code. What's left of FFmpeg's
  AltiVec on VMX128 (above) is the H.264 IDCT and loop filter, MPEG half-pel MC and the audio DSP; the console has to
  say what it's worth.
- **Memory:** at 1080p with 6 threads HEVC takes 71 MB and H.264 54 MB (frame threading keeps reference frames for each
  thread); with 1 thread, about 40% of that.

**The devkit (2026-12-08), libraries at `b0ab7ae`:** `verify 4`, `bench 1`, `repeat 3`, and the HTTP check against the
PC (`results/2026-12-08-devkit/ffcheck-partial.log`). The run was stopped after 33 minutes, in its last video clip:
189 checks passed and none failed, and the table below has every video clip but `vp9_1080.webm`. Not reached: that
clip's 6-thread checks and timings, and the audio-only clips (`aac.m4a` to `pcm.wav`); the 480p clips' sound tracks
(AAC, AC-3, MP3, MP2, Vorbis, Opus) were checked and timed.
- **Correct on the console:** every video clip checked decodes bit-exactly as on the PC in all four ways, libswscale's
  BGRA matches, the sound tracks match (Opus within the float tolerance), and the HTTP demux gives the file's 161
  packets.
- **Speed:** the console decodes 3 to 7 times slower than Xenia on this PC. With 6 threads, real time (30 fps) holds
  for H.264, VP8, MPEG-4 and MPEG-2 to 720p and for MPEG-4 and MPEG-2 at 1080p; H.264 1080p reaches 22 fps, and HEVC
  and VP9 only 23-32 fps at 480p and 16-17 at 720p.
- **Threads:** 6 threads are 2 to 3.1 times faster than 1: about 3 times for H.264 and VP8, 2.4 to 2.9 for HEVC, 2 to
  2.6 for VP9, 2.3 to 2.9 for MPEG-4 and MPEG-2, more at the larger sizes.
- **AltiVec:** no difference on the console either, within 1% with 1 thread. MPEG-2 with 6 threads swings both ways
  (335 against 443 fps at 480p, 217 against 172 at 720p), which looks like slice threading's noise, not AltiVec.
- **libswscale to BGRA is the bottleneck:** 33.5 fps at 480p, 14.8 at 720p, 6.5 at 1080p, AltiVec or not, on one
  thread. Frames have to go to the GPU as YUV (a shader converts them), not through libswscale.
- **Memory:** malloc's peak matches Xenia's (H.264 1080p 55 MB, HEVC 73 MB with 6 threads); the kernel's peak in use is
  about 10 MB above it. 463 MB was free at the start.
- Not answered yet: whether `blockdsp`'s `dcbzl` probe picks the 128-byte clear.
- **HEVC**, the slowest, is looked at in `HEVC.md`: two thirds of its time is motion compensation, slow on Xenon
  because `mullw` takes 11 cycles and `lha` 21; a bit-exact C prototype without them decodes 68-83% faster.

| clip | decoder | size | frames | C, 1 thread | AltiVec, 1 thread | C, 6 threads | AltiVec, 6 threads | MB, 1 thread | MB, 6 threads |
|---|---|---|---|---|---|---|---|---|---|
| h264_480.mp4 | h264 | 854x480 | 60 | 38.5 | 38.5 | 113.6 | 119.4 | 5 | 13 |
| hevc_480.mkv | hevc | 854x480 | 60 | 13.0 | 13.0 | 31.7 | 31.3 | 6 | 15 |
| mpeg4_480.avi | mpeg4 | 854x480 | 60 | 139.1 | 139.0 | 318.0 | 316.6 | 3 | 10 |
| mpeg2_480.mpg | mpeg2video | 854x480 | 60 | 169.1 | 168.6 | 335.0 | 443.3 | 2 | 2 |
| vp8_480.webm | vp8 | 854x480 | 60 | 36.1 | 36.2 | 107.8 | 107.7 | 2 | 6 |
| vp9_480.webm | vp9 | 854x480 | 60 | 11.6 | 11.6 | 23.2 | 23.2 | 3 | 7 |
| h264_720.mp4 | h264 | 1280x720 | 60 | 17.8 | 17.8 | 50.8 | 51.0 | 10 | 26 |
| hevc_720.mkv | hevc | 1280x720 | 60 | 6.2 | 6.2 | 17.0 | 17.0 | 13 | 32 |
| mpeg4_720.avi | mpeg4 | 1280x720 | 60 | 65.2 | 65.2 | 155.0 | 155.3 | 6 | 21 |
| mpeg2_720.ts | mpeg2video | 1280x720 | 60 | 80.2 | 80.2 | 217.3 | 172.0 | 4 | 4 |
| vp8_720.webm | vp8 | 1280x720 | 60 | 17.9 | 17.9 | 53.8 | 53.9 | 5 | 12 |
| vp9_720.webm | vp9 | 1280x720 | 60 | 6.1 | 6.1 | 16.0 | 16.0 | 6 | 14 |
| h264_1080.mp4 | h264 | 1920x1080 | 60 | 7.3 | 7.3 | 22.3 | 22.3 | 22 | 54 |
| hevc_1080.mkv | hevc | 1920x1080 | 60 | 3.0 | 3.0 | 8.6 | 8.6 | 29 | 71 |
| mpeg4_1080.avi | mpeg4 | 1920x1080 | 60 | 27.1 | 27.1 | 74.9 | 74.4 | 13 | 44 |
| mpeg2_1080.ts | mpeg2video | 1920x1080 | 60 | 32.1 | 32.0 | 92.0 | 85.1 | 9 | 9 |
| vp8_1080.webm | vp8 | 1920x1080 | 60 | 8.2 | 8.2 | 25.2 | 25.3 | 12 | 27 |

**The devkit (2026-12-09), libraries at `d051fd52ed`:** the 60 checks on 10-second cuts of five 1080p episodes
(two H.264 High at about 15 Mbit/s, one HEVC Main, two HEVC Main 10; the cuts aren't in the repository) all passed,
so the VMX128 luma and chroma motion compensation, HEVC's 10-bit motion compensation and the H.264 CABAC change decode
bit-exactly on the console as on the PC (`results/2026-12-09-devkit/ffcheck-real.log`). Malloc's peak was 51 MB for
the H.264 cuts and 92 MB for HEVC Main 10. Timed with `tests/codecbench` on a 30-second H.264 cut: 8.8 fps on one
thread, 25.1 on five (hardware threads 1-5, as the ADK placed them), 29.7 on five without the loop filter and 28.8
on all six.

## Every decoder on the devkit (2026-12-18)

`tests/checkasm` (`xsdk/tests/checkasm`) is FFmpeg's checkasm as a title: on the console it runs every function this
build has in AltiVec or VMX128 against FFmpeg's C, on random data, and with `--bench` times both. All 743 tests pass
on the devkit, the same as in Xenia. And `tests/ffcheck` decodes the 1080p and 720p clips below of HEVC (8 and
10-bit), VP8, VP9 (8 and 10-bit) and H.264 on the console to the same frames as the PC, in C and with AltiVec, on one
thread and six: 90 checks, all passing. Its timings in cycles, against C on the console: H.264 luma motion compensation 2
to 8 times faster, VP8's 6-tap filters 4 to 9, VP8's loop filters 1.5 to 6, HEVC's weighted and bi prediction 4 to 6,
SAO edge 10 to 12 and band 6; a few are slower than C on small blocks (the H.264 4x4 transform and horizontal luma
loop filter, VC-1's loop filter when it changes nothing, HEVC's luma deblocking on a weak or skipped edge, VP9's
16x16 horizontal intra prediction and 4x4 transforms, HEVC's 6-wide full-pel copies). Where that was tried in a
decoder it was no loss: with the H.264 ones turned off, 1080p H.264 decoded 1% slower, and HEVC's deblocking took
2.6% of the time in place of 6%.

New since the last measurements: **VP9** (`ppc/vp9dsp_vmx128.c`) and **VP8** (`ppc/vp8dsp_vmx128.c`) motion
compensation in floats, through one filter for any even number of taps (`ppc/subpel_vmx128.h`), VP8's transforms and
loop filters, and VP9's inverse transforms, loop filters and intra prediction; and **HEVC** (`ppc/hevcdsp.c`): at 8 bits its full-pel, bi and weighted
prediction, the weighted form of its filtered motion compensation, SAO, and luma deblocking; at 10 bits (Main 10)
the full-pel, bi and weighted prediction, SAO and luma deblocking, eight 16-bit samples a vector. Chroma deblocking
is still C at both depths (under 1% of the time), and so is Main 10's filtered motion compensation (about a fifth).

`tests/codecbench`, 96 frames of a Mandelbrot zoom (about 1-5 Mbit/s; two seconds of interlaced clips) in each video
codec, frames a second. "6 threads" is the player's own setting: frame or slice threads on all six hardware threads.

| codec | 1080p, 1 thread | 1080p, 6 threads | 1080p, 6, no loop filter | 720p, 6 threads | before (1080p, 6) |
|---|---|---|---|---|---|
| H.264 High | 9.3 | 29.8 | 35.9 | 66.3 | 29.8 |
| H.264, interlaced | 7.4 | 24.3 | 28.7 | | 24.4 |
| HEVC Main | 7.6 | 20.6 | 25.7 | 42.1 | 15.2 |
| HEVC Main 10 | 5.8 | 15.8 | 20.1 | 28.0 (before 10-bit VMX128) | 13.3 |
| VP9 | 13.5 | 35.4 | | 69.7 | 13.8 |
| VP9 Profile 2 (10-bit) | 8.4 | 25.9 | | 51.4 | 12.0 |
| VP8 | 15.7 | 47.7 | 67.7 | 113.7 | 17.6 |
| VC-1 Advanced | 15.7 | 48.9 | 66.3 | | 48.5 |
| VC-1, interlaced fields | 12.0 | 12.0 | 16.1 | | |
| VC-1, interlaced frames | 10.8 | 15.7 | 23.0 | | |
| WMV 9 (wmv3) | 16.3 | 50.4 | 71.1 | | 50.7 |
| MPEG-2 | 26.6 | 76.9 | | 165.4 | 77 |
| MPEG-2, interlaced | 23.5 | 48.2 | | | 48 |
| MPEG-1 | 27.8 | 60.6 | | 136.6 | 59.5 |
| MPEG-4 Part 2 | 25.7 | 24.5 | | 57.6 | 24.4 |
| Theora | 21.9 | 67.8 | 70.9 | 139.8 | 67.5 |
| MS-MPEG4 v2 / v3 | 31.5 / 30.8 | the same | | 75 | |
| WMV 7 (wmv1) | 31.8 | the same | | 75.5 | |
| WMV 8 (wmv2) | 21.1 | the same | | 50.0 | |
| Flash video (Sorenson) | 36.3 | 37.3 | | 86.7 | |
| Motion JPEG | 17.4 | the same | | 35.5 | |

What that leaves, at 1080p and 24 frames a second:

- **Below it:** 8-bit HEVC (20.6; 25.7 without the loop filter, which the player skips when it falls behind), HEVC
  Main 10 (15.8: its filtered motion compensation is still C), interlaced VC-1, WMV 8 and Motion JPEG. WMV 7/8, MS-MPEG4,
  Flash video and Motion JPEG have no threading in FFmpeg; they decode on one thread whatever the setting.
- **Interlaced VC-1 with field pictures** gains nothing from threads: a picture of two fields lets the next one start
  only once both are decoded, because the second field's header comes with its slices and a B picture after it
  scales its motion vectors by the ones the P fields leave behind (`mv_f_next`, swapped at the end of the picture).
  Even a picture of two B fields, which nothing refers to, can't let the next one start before its second field's
  header is read: frame threading copies the decoder's state to the next thread as soon as a picture says its setup
  is done, and that header and its bitplanes are written into the same state while the picture decodes. Letting it
  start earlier would need the second field's header read into state of its own and the vectors kept per picture.
- **MPEG-4 Part 2** from Xvid or DivX with "packed bitstream" B-frames waits for each frame in turn: 6 threads 24.5
  against 25.7 on one. The same clip with its B-frames unpacked does 28.8: the build has FFmpeg's
  `mpeg4_unpack_bframes` bitstream filter (`components.sh`) for a player to run them through, as the ADK's does.
- **Sound** decodes 5 times real time or more on one thread: 6-channel WMA Lossless 5.4, 6-channel FLAC 10, 6-channel
  ALAC 11.5, DTS 22, AC-3 and E-AC-3 40, everything else more.

## Using it from the ADK

The Xbox 360 ADK plays media with these libraries (its `docs/media.md`; run in Xenia only so far). The pieces, and
what each still lacks:

- **The playback shim,** the ADK's `native/adk_media.c`. FFmpeg's API is too wide and too pointer-heavy to P/Invoke
  piece by piece from .NET, so the shim owns the whole pipeline and gives managed code a dozen calls (open a file or
  URL, its streams, play, pause, seek, the position, the state, the newest frame, close), exported by ordinal. Inside: a demux thread (`av_read_frame`) feeding a packet queue for each stream, a video thread and an
  audio one, and the clock: the audio sets it, video frames are shown when it reaches them and dropped when late, and
  it runs by itself where there is no audio. The ADK wraps it in `MediaPlayer` and a `VideoView` control.
- **A DLL of its own.** The shim and the five `lib*.a` are linked into `adkmedia.dll` (the ADK's `native/media`,
  `tools/Build-MediaDll.ps1`), a title DLL built with xsdk's `elf2xex --title-dll` at 0x88000000: 8.3 MB, 10.2 MB
  loaded. The DLL has its own xsdk C runtime, which its first export sets up (heap, locks, pthreads), since the title
  that loads it, the ADK's .NET host, has one of its own. An app that sets `Adk360Media` gets it beside
  `default.xex`, with `COPYING.LGPLv2.1` and a notice, and the .NET runtime loads it (`XexLoadImage`) the first time a
  player opens: 74 ms in Xenia. The host stays the same for every app. The ADK's `native/media/ffmpeg-xenon.commit`
  is the commit it was tested with, and its Makefile warns when `FFMPEG_OUT`'s differs. A title that wants a smaller
  DLL can drop decoders from `components.sh`. dotnet-runtime-xenon's `link_check.sh` `FFMPEG=1` still links the
  libraries into a host instead, for a title that wants them there.
- **Threads.** `av_xsdk_set_hardware_threads()` (`libavutil/xsdk.h`, this branch's) sets the hardware threads
  FFmpeg's own threads go on, round-robin; by default they go over all six from their creator's. The ADK's shim puts
  them on 3, 4 and 5 (`thread_count` 3, frame and slice threading), off the UI's hardware thread 0 and the render's 2,
  with its demux and audio threads on 1 and its video thread on 3.
- **Audio out through xsdk.** `xsdk/audio.h` takes 256-sample frames of 6 channels at 48 kHz, as big-endian floats a
  channel after another (`xsdk_audio_open`, `xsdk_audio_next_frame`, `xsdk_audio_queue_frame`). libswresample does all
  of the conversion in one `swr_convert`: to 48 kHz, `AV_SAMPLE_FMT_FLTP` (planar float, which is native big-endian on
  the console), and the 5.1 layout in xsdk's channel order (FL, FR, FC, LFE, BL, BR: FFmpeg's `AV_CH_LAYOUT_5POINT1_BACK`
  order), stereo upmixed or left in the front pair with the rest silent. The feeder thread fills a frame from a ring
  of converted samples; `xsdk_audio_stats` tells whether it falls behind. Its played count is the audio clock.
- **Video frames to the GPU.** The ADK's shim converted frames to BGRA on its video thread at first, which
  is fine at 480p, but libswscale's YUV to BGRA took 11-12 ms a 720p frame and 21-28 ms a 1080p one in Xenia, a frame's
  whole time budget. Upload the three planes of each `yuv420p` frame as 8-bit textures (Y at full size, U
  and V at half; `xsdk_texture_*`, or vulkan4xenon images for an Avalonia app drawing with Skia's Ganesh) and convert in
  a pixel shader (BT.601 or BT.709 by the frame's `colorspace`, limited or full range by `color_range`), which also
  scales to the screen. Decoders hand out frames whose rows are padded (`linesize`), so upload row by row or give the
  decoder a `get_buffer2` that allocates rows at the texture's pitch. 10-bit formats (HEVC Main 10, VP9 profile 2)
  decode to `yuv420p10` and need 16-bit textures; the checks cover 8-bit only.
- **Memory within 512 MB.** The table above has the decoders' peak heap (Xenia's; the console's is still to measure).
  The check title has 476 MB free at the start in Xenia, and in an app the .NET runtime, the app and its textures
  need their share. Frame threading keeps a frame
  context and its reference frames for each thread: at 1080p a frame is 3 MB, and H.264 or HEVC with 6 threads holds
  tens of frames. Cap `thread_count` at 4 for 1080p, keep the packet queues to a few seconds (`AVFormatContext`'s
  `max_analyze_duration` and the shim's own limit), and free the frame pool between files. Read files through FFmpeg's
  `file` protocol (xsdk's `open`/`read`, any of `game:`, `hdd:`, `usb:`); the `http` protocol works over xsdk's sockets
  (the HTTP check above), but there's no TLS (`https`), which would need OpenSSL or mbedTLS linked in.

## xsdk gaps found

What FFmpeg needed that xsdk's C library doesn't have. Each is handled in FFmpeg's `configure`, which finds them
missing by linking, as it would on any C library without them; none is worked around in xsdk's name:

- `getnameinfo` and `TCP_MAXSEG`: FFmpeg logs addresses with `inet_ntop` instead (IPv4 only) and ignores `tcp_mss`.
- `clock()`: newlib's needs `times()`, which xsdk doesn't provide, so a call to `clock()` fails to link. FFmpeg's
  random seed now takes `getentropy()` (which xsdk has) first, and times itself with `av_gettime_relative()` instead.
  xsdk could implement `times()` for any other program that calls `clock()`.
- `pipe()`: only the UDP protocol needs one (to wake a wait), and it isn't built.
- `pthread_create` places a new thread on its creator's hardware thread (xsdk's `docs/GUIDE.md`, "Threads and where they
  run"), as the console's kernel does. That's xsdk's design, not a bug, but a library with its own thread pool must
  place its threads itself, as this branch now does.
