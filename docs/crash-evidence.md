# Crash Evidence Ledger

The crash evidence module records the scene, lifecycle phase, and resource-loading
stage immediately before a process failure. It is designed for online games where a
single crash message or native stack is insufficient to reproduce the failure.

## What it records

`ax::CrashTracer` keeps a bounded current context and writes authenticated records for:

- Scene requests, pushes, pops, replacements, and actual `Director::setNextScene()`
  transitions.
- Resource stages such as lookup, open, decode, upload, ready, and failure.
- Application-defined checkpoints, notes, and explicit crash events.
- A best-effort sealed crash marker from fatal POSIX signal handlers.

The engine already wires the main lifecycle points in `axmol/base/Director.cpp` and the
synchronous texture cache miss path in `axmol/renderer/TextureCache.cpp`. Application code
can add finer-grained resource stages with `ax::CrashTracer` or
`ax::CrashResourceScope`.

## Bounded storage and memory

The ledger is a fixed-size circular file rather than an unbounded text log.

Each slot contains a fixed binary header, four bounded UTF-8 fields
(`scene`, `phase`, `resource`, `detail`), a previous record MAC, and an HMAC-SHA256 MAC.
The default configuration is:

- `slotCount = 256`
- `payloadCapacity = 512`
- one slot size = `74 + 512 + 32 = 618` bytes
- ledger size = `64 + 256 * 618 = 158272` bytes, about 155 KiB

The hard API limits are 4096 slots and 2048 payload bytes, so the largest possible ledger
is about 8.42 MiB. Oversized fields are truncated to the slot budget and the
`kRecordFlagTruncated` flag is set. Old slots are overwritten in sequence order; the
retained records always form the latest bounded window.

The recorder does not keep an unbounded event vector in memory. Normal appends use one
small slot buffer, and verification reads one slot at a time. The process-wide tracer
keeps only the current short context strings and fixed signal-safe context arrays.

## Tamper detection

Every record is authenticated with self-contained HMAC-SHA256; the module has no new
third-party dependency. The MAC covers the record metadata and payload. Each record also
stores the MAC of the preceding retained record.

`ax::CrashEvidenceStore::verify()` and `ax::CrashEvidenceStore::verifyFile()` check:

- ledger magic, version, header size, and geometry;
- record magic and slot geometry;
- HMAC with the supplied key in constant time;
- sequence-to-physical-slot mapping;
- consecutive sequence and previous-MAC chain links;
- payload length and field encoding.

A flipped byte, changed field, moved slot, deleted chain link, or record sealed with another
key produces `CrashEvidenceReport::intact == false` and reports the invalid slot indexes.
Upload pipelines should reject any report that is not intact rather than treating the file
as valid evidence.

A crash signal writes a separate one-slot `<ledger-path>.crash` marker using a fixed stack
buffer and raw file writes. On the next successful `open()`, a valid marker is decoded and
appended to the chained ledger; an invalid marker is renamed to
`<ledger-path>.crash.tampered` and is not imported.

## Key management

For zero-configuration engine integration, `CrashEvidenceConfig::signingKey` is empty and
the module uses a built-in domain-separated key. This detects accidental corruption and
casual modification. It is not a security boundary against an attacker who can read the
engine source and recompute the public/default MAC.

For production evidence, supply a deployment-specific 32-byte key through
`CrashEvidenceConfig::signingKey` and keep the same key in the ingestion/verification
service. The key must not be logged or uploaded with the evidence file. For stronger
non-repudiation, combine the ledger with an external asymmetric signature, OS keystore, or
platform crash reporter.

## Application usage

The engine creates a default ledger under
`FileUtils::getInstance()->getWritablePath() + "crash-evidence.axce"` during
`Director::init()`. To use a production key or install fatal-signal handling explicitly:

```cpp
#include "axmol/base/CrashEvidence.h"

ax::CrashEvidenceConfig config;
config.path = ax::FileUtils::getInstance()->getWritablePath() + "crash-evidence.axce";
config.signingKey = productionKey.data();
config.signingKeySize = productionKey.size();
config.fsyncEachRecord = false;

if (!ax::CrashTracer::instance().start(config, /*installSignalHandlers=*/true))
{
    AXLOGE("Crash evidence unavailable: {}", ax::CrashTracer::instance().lastError());
}
```

Mark application resource stages around long-running loading:

```cpp
ax::CrashResourceScope scope("assets/world/boss.pvr",
                            ax::CrashStage::ResourceDecode,
                            "boss-texture");
bool loaded = loadBossTexture();
scope.complete(loaded, loaded ? "decode-complete" : "decode-failed");
```

Verify an uploaded file before parsing business fields:

```cpp
const auto report = ax::CrashEvidenceStore::verifyFile(evidencePath, key.data(), key.size());
if (!report.intact)
{
    rejectOrQuarantine(evidencePath, report.error);
    return;
}
for (const ax::CrashEvidenceEntry& entry : report.entries)
{
    // entry.sequence, entry.timestampMs, entry.type, entry.stage,
    // entry.scene, entry.phase, entry.resource, entry.detail
}
```

## Testing

The doctest suite is registered in `tests/unit-tests/CMakeLists.txt` as
`Source/axmol/base/CrashEvidenceTests.cpp`. It covers authenticated recording, restart chain
continuation, ring capacity and overwrite, field truncation, byte tampering, wrong-key
rejection, crash-marker import, and the singleton tracer API.

After configuring and building the unit-tests target:

```bash
./unit-tests --test-suite='base/CrashEvidence'
```

## Scope and limitations

This module answers “which scene and resource stage was active when the process failed”
with bounded, verifiable records. It does not replace native minidumps, symbolicated stack
traces, or platform crash reporters. Use it alongside Breakpad/Crashpad or the platform
crash facility when full call stacks and memory dumps are required.
