# Atomic-Stockfish on OpenBench

Atomic-Stockfish is a public-source OpenBench engine. A worker builds it from
`src/` with this contract:

```text
make -j EXE=<output> CXX=<compiler> EVALFILE=<absolute-network-path>
```

When `EVALFILE` is present, the default Make goal runs `profile-build` for the
worker's own processor (`ARCH=native`) with the host compiler family (`mingw`
on Windows, `gcc` elsewhere), while forwarding the worker's `EXE` and `CXX`
unchanged. The bench must not depend on the architecture, so OpenBench's bench
check before every test still compares the same number on every machine; a
build whose SIMD path disagrees stops there instead of playing games.

Both engines of a test are built from their own sources, so a dev and a base
from opposite sides of the commit that introduced the profiled build would be
built differently, one profiled and one not, about 8% apart in speed. Bases
must come from that commit or later. Without `EVALFILE`, ordinary developer
invocations keep the upstream `help` default. OpenBench first authenticates the
SHA-addressed network; the shim copies it to the canonical short name inside
the worker's ephemeral checkout and embeds it in the executable. The resulting
binary has no dependency on the temporary source directory or a worker-specific
absolute path.

The default network, `atomic-a3e16ec61fc6.nnue` (Varifish's, trained by aiorla),
has SHA-256
`A3E16EC61FC6ADE217B5DBF015B664EF6BD0CBF333536D2FAE31787A7A4D2D7E`.
With that network, the deterministic bare `bench` contract is:

```text
Bench: 741199
```

On the same source, the previous default `atomic-ft5-0p8B.nnue` (SHA-256
`C8E590D82EFC3D29DFEBA37323EFD5FB094744E3561A07D58D9780C5C05DB807`) gives
`Bench: 659511`, the one before it, `atomic-ft3b-1p2B.nnue` (SHA-256
`A32645EA6749C2500119BD53B55CC5BAF2F6C502659F247E5E5CA4F26EA48E29`) gives
`Bench: 526525`, and the frozen reference `atomic_run3b_e202_l05.nnue`
(SHA-256 `99DC67EABF26A64FAEECA3A88B4C38597A840B8D4A874B9F2CF658C6F92A04A6`)
gives `Bench: 620979`.

OpenBench strength tests use `Use NNUE=true`; `Use NNUE=pure` remains reserved
for data generation. The engine evaluates with NNUE only, so there is no
classical play mode: `Use NNUE=false` is no longer a value of the option, and an
engine that receives it ignores it and keeps playing with NNUE. Presets that
set it no longer compare anything and must not be used.

Atomic tablebases are worker-local artifacts. Start capable workers with
`--atomic-syzygy <path>`; the OpenBench server schedules required six-man jobs
only to workers that validate a complete `.atbw` set. Cutechess Atomic
adjudication does not understand `.atbw`/`.atbz`, so Atomic tests must keep
Syzygy adjudication disabled and use engine-side `SyzygyPath` probing only.

An additive experimental datagen contract V2 consumes OpenBench v40's complete
`syzygy`, `syzygy_manifest_sha256`, `syzygy_max`, `teacher_mode` field group.
The worker is authoritative for inventory-file authentication; the engine pins
the same official SHA, requires exactly loaded six-piece tables, derives the
three fixed probe options and binds the claim plus native probe/hit counters to
new manifest/attestation/bundle schemas. `producer_sha256` is supported as an
orthogonal executable-artifact identity. Teacher mode is byte-exact `pure` or
`true`. ADR 0007 fixes publicable production datagen to `pure`; `true` remains
available only as an authenticated control. Implementing this capability does
not launch or use OpenBench.
