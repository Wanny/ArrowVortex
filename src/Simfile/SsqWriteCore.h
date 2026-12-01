#pragma once

// Format layer of the SSQ writer.
//
// Layout facts, checked against a real DDR file (lege.csq):
//  - Chunks are written in ascending order of type (1, 2, 3.., 4, 5), the
//    order of the difficulty-style varies by file.
//  - Every chunk length is a multiple of 4 and includes its trailing zeros.
//  - In a step chunk the panel bytes are padded to an even count before the
//    extra-data pairs.
//  - Every hold end is its own event (panels = 0) with a single panel bit,
//    even when several holds end on the same position.
//  - The file ends with an int32 0.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace Vortex {
namespace SsqWrite {

const int kRate = 150;  // Timing ticks per second.
const int kRowsPerBeat = 48;
const int kRowsPerMeasure = 192;
const int kMeasureLength = 4096;
const double kFallbackBpm = 120.0;

// Distance from the last note to the end of the song when the original end
// is not known.
const int kDefaultEndPadding = 2048;

enum : int16_t {
    kChunkTimings = 1,
    kChunkTriggers = 2,
    kChunkSteps = 3,
    kChunkMeta = 9,
};

struct Chunk {
    int16_t type = 0;
    int16_t config = 0;
    std::vector<uint8_t> data;
};

typedef std::vector<std::string> Warnings;

inline void Warn(Warnings* w, const std::string& msg) {
    if (w) w->push_back(msg);
}

// ================================================================================================
// Byte helpers (little endian, independent of the host).

inline void Put8(std::vector<uint8_t>& b, uint32_t v) {
    b.push_back(static_cast<uint8_t>(v & 0xFF));
}

inline void Put16(std::vector<uint8_t>& b, uint32_t v) {
    Put8(b, v);
    Put8(b, v >> 8);
}

inline void Put32(std::vector<uint8_t>& b, uint32_t v) {
    Put16(b, v);
    Put16(b, v >> 16);
}

// ================================================================================================
// Positions. 4096 per measure in SSQ, 192 per measure in Arrow Vortex.

// 4096/192 = 64/3 positions per row, rounded to nearest.
inline int RowToPosition(int row) {
    long long r = static_cast<long long>(row) * 64;
    return static_cast<int>(r >= 0 ? (r + 1) / 3 : -((-r + 1) / 3));
}

// Same conversion as the loader (3/64 rows per position).
inline int PositionToRow(int position) {
    long long r = static_cast<long long>(position) * 3;
    return static_cast<int>(r >= 0 ? (r + 32) / 64 : -((-r + 32) / 64));
}

// ================================================================================================
// Tempo (chunk type 1).

struct BpmPoint {
    int row;
    double bpm;
};

struct StopPoint {
    int row;
    double seconds;
};

struct TimingPoint {
    int position, ticks;
};

// Converts Arrow Vortex tempo data to SSQ (position, ticks) pairs.
//  - The first point is (0, -offset * rate), which is what the loader inverts.
//  - A BPM change is a point at its row; the loader infers the BPM of each
//    segment from the next point.
//  - A stop is two points with the same position.
//  - A last point at endPosition closes the final segment.
// Ticks are rounded from absolute times so the error never accumulates.
inline std::vector<TimingPoint> BuildTiming(double offset,
                                            std::vector<BpmPoint> bpms,
                                            std::vector<StopPoint> stops,
                                            int endPosition, Warnings* warn) {
    auto removeBadBpm = [&](const BpmPoint& b) {
        if (b.bpm > 0.0 && std::isfinite(b.bpm)) return false;
        Warn(warn, "Ignored a non-positive BPM at row " +
                       std::to_string(b.row) + ".");
        return true;
    };
    bpms.erase(std::remove_if(bpms.begin(), bpms.end(), removeBadBpm),
               bpms.end());

    auto removeBadStop = [&](const StopPoint& s) {
        if (s.seconds > 0.0) return s.row < 0;
        if (s.seconds < 0.0)
            Warn(warn, "Ignored a negative stop at row " +
                           std::to_string(s.row) + ".");
        return true;
    };
    stops.erase(std::remove_if(stops.begin(), stops.end(), removeBadStop),
                stops.end());

    std::stable_sort(
        bpms.begin(), bpms.end(),
        [](const BpmPoint& a, const BpmPoint& b) { return a.row < b.row; });
    std::stable_sort(
        stops.begin(), stops.end(),
        [](const StopPoint& a, const StopPoint& b) { return a.row < b.row; });

    auto toTicks = [](double sec) {
        return static_cast<int>(std::llround(sec * kRate));
    };

    std::vector<TimingPoint> pts;
    auto push = [&](int row, double sec) {
        TimingPoint p{RowToPosition(row), toTicks(sec)};
        if (!pts.empty() && pts.back().position == p.position &&
            pts.back().ticks == p.ticks)
            return;
        pts.push_back(p);
    };

    double bpm = bpms.empty() ? kFallbackBpm : bpms.front().bpm;
    double time = -offset;
    int row = 0;
    push(0, time);

    size_t bi = 0, si = 0;
    while (bi < bpms.size() || si < stops.size()) {
        int next = INT32_MAX;
        if (bi < bpms.size()) next = bpms[bi].row;
        if (si < stops.size()) next = std::min(next, stops[si].row);
        next = std::max(next, row);

        time += (next - row) * 60.0 / (kRowsPerBeat * bpm);
        row = next;

        double stopSeconds = 0.0;
        bool hasStop = false;
        while (si < stops.size() && stops[si].row <= row) {
            stopSeconds += stops[si].seconds;
            hasStop = true;
            ++si;
        }
        double newBpm = bpm;
        while (bi < bpms.size() && bpms[bi].row <= row) {
            newBpm = bpms[bi].bpm;
            ++bi;
        }

        push(row, time);
        if (hasStop) {
            time += stopSeconds;
            push(row, time);
        }
        bpm = newBpm;
    }

    double endRow = endPosition * 3.0 / 64.0;
    if (endRow <= row || endPosition <= pts.back().position) {
        endPosition = RowToPosition(row + kRowsPerMeasure);
        endRow = row + kRowsPerMeasure;
        Warn(warn,
             "End of song was not after the last tempo change; "
             "moved it one measure further.");
    }
    time += (endRow - row) * 60.0 / (kRowsPerBeat * bpm);
    pts.push_back({endPosition, toTicks(time)});
    return pts;
}

inline Chunk MakeTimingChunk(const std::vector<TimingPoint>& pts) {
    Chunk c;
    c.type = kChunkTimings;
    c.config = static_cast<int16_t>(kRate);
    Put32(c.data, static_cast<uint32_t>(pts.size()));
    for (const auto& p : pts) Put32(c.data, static_cast<uint32_t>(p.position));
    for (const auto& p : pts) Put32(c.data, static_cast<uint32_t>(p.ticks));
    return c;
}

// ================================================================================================
// Start/end chunk (type 2).
//
// Only one sample has been inspected: 6 positions followed by 6 uint16
// values. The values are copied verbatim from that sample; only the last two
// positions (end of the song - 1024, end of the song) are computed. The chunk
// is always regenerated when saving; it is never copied from a loaded file.

inline Chunk MakeTriggerChunk(int endPosition) {
    static const uint16_t kValues[6] = {0x0401, 0x0102, 0x0202,
                                        0x0502, 0x0302, 0x0402};
    const int positions[6] = {
        0, 0, kMeasureLength, kMeasureLength, endPosition - 1024, endPosition};
    Chunk c;
    c.type = kChunkTriggers;
    c.config = 1;
    Put32(c.data, 6);
    for (int p : positions) Put32(c.data, static_cast<uint32_t>(p));
    for (uint16_t v : kValues) Put16(c.data, v);
    return c;
}

// ================================================================================================
// Steps (chunk type 3).

enum class NoteKind { Tap, Hold, Mine };
enum class Layout { Single, Solo, Double };

struct NoteIn {
    int row, endRow, col;
    NoteKind kind;
};

struct StepEvent {
    int position;
    uint8_t panels, extraPanels, extraInfo;
};

// Number of steps and hold heads in the first measure (rows 0-191).
// Mines are not counted.
inline int CountStepsInFirstMeasure(const std::vector<NoteIn>& notes) {
    int count = 0;
    for (const NoteIn& n : notes) {
        if (n.kind != NoteKind::Mine && n.row >= 0 && n.row < kRowsPerMeasure)
            ++count;
    }
    return count;
}

inline int LayoutCols(Layout l) {
    return l == Layout::Single ? 4 : (l == Layout::Solo ? 6 : 8);
}

// Low byte of the chartId: (players << 4) | columns per player.
inline uint16_t MakeChartId(int difficultyCode, Layout l) {
    uint16_t low =
        l == Layout::Single ? 0x14 : (l == Layout::Solo ? 0x16 : 0x18);
    return static_cast<uint16_t>((difficultyCode << 8) | low);
}

// Reverting the solo panel mapping used in LoadSsq.cpp.
const int kSoloBitOfColumn[6] = {0, 4, 1, 2, 5, 3};

// Solo SSQ files use bit 6 for UpRight and leave bit 5 unused.
inline uint8_t ExpandSoloPanels(uint8_t panels) {
    return static_cast<uint8_t>((panels & 0x1F) | ((panels & 0x20) << 1));
}

inline uint8_t PanelMask(int col, Layout l) {
    if (l == Layout::Solo)
        return ExpandSoloPanels(
            static_cast<uint8_t>(1 << kSoloBitOfColumn[col]));
    return static_cast<uint8_t>(1 << col);
}

inline std::vector<StepEvent> BuildStepEvents(const std::vector<NoteIn>& notes,
                                              Layout layout, Warnings* warn) {
    const int numCols = LayoutCols(layout);
    const bool isSolo = layout == Layout::Solo;
    const int numPads = layout == Layout::Double ? 2 : 1;

    struct Acc {
        uint8_t taps = 0;
        uint8_t mines = 0;  // One bit per column, 8 columns max.
    };
    std::map<int, Acc> heads;
    std::vector<StepEvent> events;

    for (const NoteIn& n : notes) {
        if (n.col < 0 || n.col >= numCols || n.row < 0) {
            Warn(warn, "Ignored a note outside of the chart (row " +
                           std::to_string(n.row) + ", column " +
                           std::to_string(n.col) + ").");
            continue;
        }
        const int pos = RowToPosition(n.row);
        Acc& acc = heads[pos];
        const uint8_t mask = PanelMask(n.col, layout);

        if (n.kind == NoteKind::Mine) {
            if (isSolo) {
                Warn(warn, "Mines can't be stored in solo charts.");
            } else {
                acc.mines = static_cast<uint8_t>(acc.mines | (1 << n.col));
            }
            continue;
        }

        acc.taps = static_cast<uint8_t>(acc.taps | mask);
        if (n.kind != NoteKind::Hold || n.endRow <= n.row) continue;

        const int endPos = RowToPosition(n.endRow);
        if (endPos <= pos) {
            Warn(warn, "Hold too short to be stored (row " +
                           std::to_string(n.row) + "); written as a tap.");
            continue;
        }
        events.push_back({endPos, 0, mask, 0x01});
    }

    std::vector<StepEvent> steps;
    for (auto& kv : heads) {
        uint8_t taps = kv.second.taps;
        uint8_t shock = 0;
        if (!isSolo) {
            for (int pad = 0; pad < numPads; ++pad) {
                const uint8_t padBits = static_cast<uint8_t>(0x0F << (4 * pad));
                const uint8_t mines = kv.second.mines & padBits;
                if (mines == padBits) {
                    shock = static_cast<uint8_t>(shock | padBits);
                } else if (mines) {
                    Warn(warn,
                         "A mine that doesn't cover the whole pad can't "
                         "be stored (position " +
                             std::to_string(kv.first) + ").");
                }
                // All four panels of a pad would be read back as a shock.
                if ((shock & padBits) || (taps & padBits) == padBits) {
                    if (taps & padBits)
                        Warn(warn,
                             "Dropped four simultaneous steps that "
                             "would be read as a shock (position " +
                                 std::to_string(kv.first) + ").");
                    taps = static_cast<uint8_t>(taps & ~padBits);
                }
            }
        }
        const uint8_t panels = static_cast<uint8_t>(taps | shock);
        if (panels) steps.push_back({kv.first, panels, 0, 0});
    }

    // Hold ends go before the steps that share their position.
    std::stable_sort(events.begin(), events.end(),
                     [](const StepEvent& a, const StepEvent& b) {
                         if (a.position != b.position)
                             return a.position < b.position;
                         return a.extraPanels < b.extraPanels;
                     });
    std::vector<StepEvent> out;
    out.reserve(events.size() + steps.size());
    size_t e = 0, s = 0;
    while (e < events.size() || s < steps.size()) {
        const bool takeEnd =
            s >= steps.size() ||
            (e < events.size() && events[e].position <= steps[s].position);
        out.push_back(takeEnd ? events[e++] : steps[s++]);
    }
    return out;
}

inline Chunk MakeStepsChunk(uint16_t chartId,
                            const std::vector<StepEvent>& events) {
    Chunk c;
    c.type = kChunkSteps;
    c.config = static_cast<int16_t>(chartId);
    Put32(c.data, static_cast<uint32_t>(events.size()));
    for (const auto& e : events)
        Put32(c.data, static_cast<uint32_t>(e.position));
    for (const auto& e : events) Put8(c.data, e.panels);
    if (events.size() & 1) Put8(c.data, 0);  // Pad to an even byte count.
    for (const auto& e : events) {
        if (e.panels != 0) continue;
        Put8(c.data, e.extraPanels);
        Put8(c.data, e.extraInfo);
    }
    return c;
}

// ================================================================================================
// Metadata (chunk type 9). Not present in the sample, layout taken from the
// loader only (12 zero-terminated strings). Keep disabled unless needed.

inline Chunk MakeMetaChunk(const std::string& title,
                           const std::string& subtitle,
                           const std::string& artist) {
    Chunk c;
    c.type = kChunkMeta;
    c.config = 0;
    const std::string* fields[3] = {&title, &subtitle, &artist};
    for (int i = 0; i < 12; ++i) {
        if (i < 3)
            c.data.insert(c.data.end(), fields[i]->begin(), fields[i]->end());
        c.data.push_back(0);
    }
    return c;
}

// ================================================================================================
// File.

// Chunks sorted by type, then by config (so by difficulty and style).
inline std::vector<uint8_t> AssembleFile(std::vector<Chunk> chunks) {
    std::stable_sort(chunks.begin(), chunks.end(),
                     [](const Chunk& a, const Chunk& b) {
                         if (a.type != b.type) return a.type < b.type;
                         return static_cast<uint16_t>(a.config) <
                                static_cast<uint16_t>(b.config);
                     });
    std::vector<uint8_t> out;
    for (const Chunk& c : chunks) {
        const size_t length = (8 + c.data.size() + 3) & ~static_cast<size_t>(3);
        Put32(out, static_cast<uint32_t>(length));
        Put16(out, static_cast<uint16_t>(c.type));
        Put16(out, static_cast<uint16_t>(c.config));
        out.insert(out.end(), c.data.begin(), c.data.end());
        out.resize(out.size() + (length - 8 - c.data.size()), 0);
    }
    Put32(out, 0);
    return out;
}

};  // namespace SsqWrite
};  // namespace Vortex
