#include <Core/Core.h>
#include <Core/Utils.h>
#include <Core/StringUtils.h>

#include <System/Debug.h>
#include <System/File.h>

#include <Simfile/Parsing.h>
#include <Simfile/Simfile.h>
#include <Simfile/Chart.h>
#include <Simfile/Tempo.h>
#include <Simfile/Notes.h>
#include <Simfile/SegmentGroup.h>
#include <Simfile/Segments.h>
#include <Simfile/SsqWriteCore.h>

#include <Managers/StyleMan.h>

#include <algorithm>
#include <fstream>
#include <set>
#include <string>
#include <vector>

namespace Vortex {
namespace Ssq {

// The metadata chunk (type 9) is not written for now.
static const bool WRITE_META_CHUNK = false;

// Inverse of ParseDifficulty in LoadSsq.cpp. Returns 0 if there is no code.
static int DifficultyCode(Difficulty d) {
    switch (d) {
        case DIFF_EASY:
            return 0x01;
        case DIFF_MEDIUM:
            return 0x02;
        case DIFF_HARD:
            return 0x03;
        case DIFF_BEGINNER:
            return 0x04;
        case DIFF_CHALLENGE:
            return 0x06;
        default:
            return 0;
    }
}

static bool GetLayout(const Chart* chart, SsqWrite::Layout& layout) {
    if (!chart->style || chart->style->numPlayers != 1) return false;
    switch (chart->style->numCols) {
        case 4:
            layout = SsqWrite::Layout::Single;
            return true;
        case 6:
            layout = SsqWrite::Layout::Solo;
            return true;
        case 8:
            layout = SsqWrite::Layout::Double;
            return true;
    }
    return false;
}

static std::vector<SsqWrite::NoteIn> CollectNotes(const Chart* chart,
                                                  SsqWrite::Warnings* warn) {
    std::vector<SsqWrite::NoteIn> out;
    size_t unsupported = 0;
    for (const Note& n : chart->notes) {
        const int col = static_cast<int>(n.col);
        if (n.type == NOTE_STEP_OR_HOLD) {
            out.push_back({n.row, n.endrow, col,
                           n.endrow > n.row ? SsqWrite::NoteKind::Hold
                                            : SsqWrite::NoteKind::Tap});
        } else if (n.type == NOTE_MINE) {
            out.push_back({n.row, n.row, col, SsqWrite::NoteKind::Mine});
        } else {
            ++unsupported;  // Rolls, lifts and fakes.
        }
    }
    if (unsupported) {
        SsqWrite::Warn(warn, std::to_string(unsupported) +
                                 " notes (rolls, lifts, fakes) can't be "
                                 "stored in SSQ and were skipped.");
    }
    return out;
}

// Range over the segments of one type, for use in range-based loops.
template <typename T>
struct SegmentRange {
    explicit SegmentRange(const Tempo* tempo)
        : first(tempo->segments->begin<T>()), last(tempo->segments->end<T>()) {}
    const T* begin() const { return first; }
    const T* end() const { return last; }
    bool empty() const { return first == last; }
    const T *first, *last;
};

template <typename T>
static bool HasSegments(const Tempo* tempo) {
    return !SegmentRange<T>(tempo).empty();
}

static void CollectTempo(const Simfile* sim, double& offset,
                         std::vector<SsqWrite::BpmPoint>& bpms,
                         std::vector<SsqWrite::StopPoint>& stops,
                         SsqWrite::Warnings* warn) {
    const Tempo* tempo = sim->tempo;
    offset = tempo->offset;
    for (const BpmChange& s : SegmentRange<BpmChange>(tempo))
        bpms.push_back({s.row, s.bpm});
    for (const Stop& s : SegmentRange<Stop>(tempo))
        stops.push_back({s.row, s.seconds});
    if (HasSegments<Delay>(tempo) || HasSegments<Warp>(tempo) ||
        HasSegments<Fake>(tempo) || HasSegments<Scroll>(tempo) ||
        HasSegments<Speed>(tempo)) {
        SsqWrite::Warn(warn,
                       "Delays, warps, fakes, scrolls and speeds can't "
                       "be stored in SSQ and were skipped.");
    }
    for (const Chart* chart : sim->charts) {
        if (chart->hasTempo()) {
            SsqWrite::Warn(warn,
                           "SSQ has a single timing for all charts: "
                           "the split timing of some charts was "
                           "ignored.");
            break;
        }
    }
}

static int LastNotePosition(const std::vector<SsqWrite::NoteIn>& notes) {
    int last = 0;
    for (const auto& n : notes) {
        last =
            std::max(last, SsqWrite::RowToPosition(std::max(n.row, n.endRow)));
    }
    return last;
}

bool SaveSsq(const Simfile* sim, bool backup) {
    fs::path path = utf8ToPath(sim->dir);
    path.append(stringToUtf8(sim->file));
    path.replace_extension(".ssq");

    SsqWrite::Warnings warnings;

    // Collect the charts that can be stored.
    struct ChartData {
        uint16_t chartId;
        SsqWrite::Layout layout;
        std::vector<SsqWrite::NoteIn> notes;
    };
    std::vector<ChartData> charts;
    std::set<uint16_t> usedIds;
    int lastPosition = 0;
    for (const Chart* chart : sim->charts) {
        SsqWrite::Layout layout;
        if (!GetLayout(chart, layout)) {
            SsqWrite::Warn(&warnings,
                           "Skipped a chart: its style can't be "
                           "stored in SSQ (only single, solo and "
                           "double).");
            continue;
        }
        const int code = DifficultyCode(chart->difficulty);
        if (code == 0) {
            SsqWrite::Warn(&warnings,
                           "Skipped an edit chart: SSQ has no "
                           "code for it.");
            continue;
        }
        const uint16_t id = SsqWrite::MakeChartId(code, layout);
        if (!usedIds.insert(id).second) {
            SsqWrite::Warn(&warnings,
                           "Skipped a chart: another chart already "
                           "has the same style and difficulty.");
            continue;
        }
        ChartData data{id, layout, CollectNotes(chart, &warnings)};
        const int early = SsqWrite::CountStepsInFirstMeasure(data.notes);
        if (early) {
            SsqWrite::Warn(&warnings, chart->description() + ": " +
                                          std::to_string(early) +
                                          " steps in the first measure.");
        }
        lastPosition = std::max(lastPosition, LastNotePosition(data.notes));
        charts.push_back(std::move(data));
    }
    if (charts.empty()) {
        HudError("There are no charts that can be saved as SSQ.");
        return false;
    }

    // The start/end chunk is always regenerated from the current notes.
    std::vector<SsqWrite::Chunk> chunks;
    const int endPosition = lastPosition + SsqWrite::kDefaultEndPadding;
    chunks.push_back(SsqWrite::MakeTriggerChunk(endPosition));

    // Chunks read from an SSQ file that Vortex doesn't interpret.
    for (const SsqChunk& c : sim->ssqChunks) {
        if (c.type == SsqWrite::kChunkTriggers) continue;
        chunks.push_back({c.type, c.config, c.data});
    }

    double offset = 0.0;
    std::vector<SsqWrite::BpmPoint> bpms;
    std::vector<SsqWrite::StopPoint> stops;
    CollectTempo(sim, offset, bpms, stops, &warnings);
    chunks.push_back(SsqWrite::MakeTimingChunk(
        SsqWrite::BuildTiming(offset, bpms, stops, endPosition, &warnings)));

    for (const ChartData& c : charts) {
        chunks.push_back(SsqWrite::MakeStepsChunk(
            c.chartId,
            SsqWrite::BuildStepEvents(c.notes, c.layout, &warnings)));
    }
    if (WRITE_META_CHUNK) {
        chunks.push_back(
            SsqWrite::MakeMetaChunk(sim->title, sim->subtitle, sim->artist));
    }
    const std::vector<uint8_t> bytes =
        SsqWrite::AssembleFile(std::move(chunks));

    // Back up the previous file if needed.
    if (backup && fs::exists(path)) {
        fs::path oldPath = path;
        oldPath.replace_extension(".ssq.old");
        std::error_code error;
        fs::rename(path, oldPath, error);
        if (error)
            HudError("Could not backup \"%s\".",
                     pathToUtf8(path.filename()).c_str());
    }

    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    if (!file.is_open()) return false;
    file.write(reinterpret_cast<const char*>(bytes.data()),
               static_cast<std::streamsize>(bytes.size()));
    if (!file) return false;

    // Report what could not be stored.
    const size_t kMaxShown = 4;
    for (size_t i = 0; i < warnings.size() && i < kMaxShown; ++i)
        HudWarning("SSQ: %s", warnings[i].c_str());
    if (warnings.size() > kMaxShown)
        HudWarning("SSQ: and %d more warnings.",
                   static_cast<int>(warnings.size() - kMaxShown));
    return true;
}

};  // namespace Ssq
};  // namespace Vortex