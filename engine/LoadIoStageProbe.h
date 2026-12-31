#pragma once

#include "engine/AssetFileSystem.h"
#include "engine/ImageAssetLoader.h"

#include <cstdint>
#include <ostream>

namespace OpenYAMM::Engine
{
// Per-stage I/O and decode accounting for the [MapLoadTiming] lines: the reads/kb/read_ms are what the stage spent
// inside the card reads and decodes/decode_ms what it spent decoding images, so delta_ms splits into waiting for the
// card, decoding and the remaining CPU work (parsing, table building, uploads). The counters are global, so reads
// done on the load workers during the stage are included in it.
struct LoadIoStageProbe
{
    AssetFileSystem::ArchiveReadCounters reads = {};
    ImageDecodeCounters decodes = {};

    LoadIoStageProbe()
    {
        reads = AssetFileSystem::archiveReadCounters();
        decodes = imageDecodeCounters();
    }

    void writeDelta(std::ostream &out)
    {
        const AssetFileSystem::ArchiveReadCounters nowReads = AssetFileSystem::archiveReadCounters();
        const ImageDecodeCounters nowDecodes = imageDecodeCounters();
        out << " reads=" << (nowReads.calls - reads.calls)
            << " kb=" << ((nowReads.bytes - reads.bytes) / 1024)
            << " read_ms=" << ((nowReads.nanoseconds - reads.nanoseconds) / 1000000)
            << " decodes=" << (nowDecodes.calls - decodes.calls)
            << " decode_ms=" << ((nowDecodes.nanoseconds - decodes.nanoseconds) / 1000000);
        reads = nowReads;
        decodes = nowDecodes;
    }
};
}
