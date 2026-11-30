// Strata core model. Every parser, the codec bridge, the inference and
// diagnostic engines, the exporters and the GUI work from these types, so
// changes here ripple everywhere: extend, do not reshape.
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace strata {

struct ByteRange {
    uint64_t offset = 0;
    uint64_t size = 0;
    [[nodiscard]] uint64_t end() const { return offset + size; }
    [[nodiscard]] bool contains(uint64_t pos) const { return pos >= offset && pos < end(); }
};

using FieldValue = std::variant<std::monostate, bool, int64_t, uint64_t, double, std::string>;

// One decoded field of a structural node. `display` is the human form
// ("1920", "avc1", "2.39:1"); `value` is the machine form for JSON. `range`
// is the field's own bytes when the parser knows them, which is what lets the
// hex view highlight a single field rather than the whole node.
struct Field {
    std::string name;
    FieldValue value;
    std::string display;
    std::optional<ByteRange> range;
    std::string note;  // optional explanation, e.g. "major brand: MP4 v2"
};

enum class Severity { Info, Warning, Error };

// Diagnostics explain why the issue matters, not only that it exists.
struct Diagnostic {
    std::string id;           // stable, kebab-case: "moov-at-end"
    Severity severity = Severity::Warning;
    std::string title;        // one line
    std::string explanation;  // why it matters to a player, editor or pipeline
    std::vector<std::string> evidence;
    std::optional<ByteRange> range;
    int stream = -1;          // index into Analysis::streams, or -1
};

struct Node;
// Fills node.children on first expansion. Must be idempotent-safe: the core
// calls it at most once per node and sets `expanded` afterwards.
using ExpandFn = std::function<void(Node&)>;

// A structural element: an ISO BMFF box, an EBML element, a TS packet group or
// PSI table, a RIFF chunk, a FLAC metadata block. `range` covers header plus
// payload; `headerSize` is the leading part of that range that is header.
struct Node {
    std::string kind;   // "box", "element", "packet", "table", "chunk", "block", "frame", "file", "group"
    std::string name;   // "moov", "Segment", "PAT", "fmt ", "STREAMINFO"
    std::string label;  // optional friendly label: "Movie Box"
    ByteRange range;
    uint64_t headerSize = 0;
    std::vector<Field> fields;
    std::vector<std::unique_ptr<Node>> children;
    Node* parent = nullptr;
    std::vector<int> diagnostics;  // indices into Analysis::diagnostics
    ExpandFn expand;               // set for lazily parsed nodes
    bool expanded = true;          // false until `expand` has run
    bool truncated = false;        // declared size runs past the data

    Node& add(std::unique_ptr<Node> child);
    Node& addChild(std::string kind, std::string name, ByteRange r, uint64_t header = 0);
    Field& field(std::string name, FieldValue v, std::string display = {}, std::optional<ByteRange> r = {});
    [[nodiscard]] const Field* findField(std::string_view name) const;
    [[nodiscard]] Node* findChild(std::string_view name);
    [[nodiscard]] const Node* findChild(std::string_view name) const;
    // Expands this node if lazy. Safe to call repeatedly.
    void ensureExpanded();
    // Slash path from root, e.g. "/moov/trak[1]/mdia/hdlr". Stable for JSON.
    [[nodiscard]] std::string path() const;
};

enum class StreamKind { Video, Audio, Subtitle, Data, Timecode, Chapters, Attachment, Metadata, Unknown };

// A reference from one stream to another or to a node, as stated by the file
// (tref 'tmcd', Matroska attachment linkage, PMT program membership...).
struct StreamRef {
    std::string type;      // "tmcd", "chap", "font", "vdep", "program"
    int target = -1;       // stream index, or -1 when it names a node
    std::string targetId;  // free-form when target is not a stream
};

struct Stream {
    int index = -1;            // position in Analysis::streams
    uint64_t id = 0;           // container id: track_ID, TrackNumber, PID
    StreamKind kind = StreamKind::Unknown;
    std::string codec;         // short id: "h264", "hevc", "aac", "pcm_s16le", "ass"
    std::string codecTag;      // as in the file: "avc1", "V_MPEGH/ISO/HEVC", "0x1b"
    std::string handler;       // MP4 hdlr type / name, Matroska CodecName
    std::string language;      // BCP-47 or ISO 639-2 as found
    std::string name;          // track title
    // Declared flags straight from the file.
    bool isDefault = false, isForced = false, isEnabled = true;
    bool hearingImpaired = false, visualImpaired = false, commentary = false, original = false;
    // Timing.
    uint64_t timescale = 0;        // ticks per second
    std::optional<double> durationSec;
    std::optional<double> startSec;
    std::optional<uint64_t> sampleCount;
    // Video.
    std::optional<uint32_t> width, height;
    std::optional<double> frameRate;  // declared nominal rate
    // Audio.
    std::optional<uint32_t> sampleRate, channels, bitsPerSample;
    std::string channelLayout;
    // Codec configuration bytes (avcC, hvcC, CodecPrivate, ESDS...), for the
    // codec bridge to decode. Points into the file.
    std::optional<ByteRange> codecConfig;
    std::vector<StreamRef> refs;
    Node* node = nullptr;          // the trak / TrackEntry / PMT entry node
    // Decoded codec parameters, filled by the codec bridge: SPS/PPS/VPS,
    // color, HDR, Dolby Vision, profiles. Same Field shape as nodes.
    std::vector<Field> codecParams;
    // Per-sample index when available (sizes, timestamps, sync flags).
    struct Sample { uint64_t offset, size; int64_t dts, pts; bool key; };
    std::vector<Sample> samples;
    std::map<std::string, std::string> tags;  // remaining metadata
};

enum class RoleKind {
    MainVideo, AlternateAngle, Commentary, AudioDescription, MainAudio, Dub,
    ForcedSubtitles, FullSubtitles, SDH, Timecode, Chapters, AttachedFont,
    EnhancementLayer, Thumbnail, Unknown
};
enum class RoleTier { Declared, Inferred };

// Strata never presents an inference as fact: every inferred role carries the
// evidence that produced it, and the tier is always shown.
struct Role {
    int stream = -1;
    RoleKind kind = RoleKind::Unknown;
    RoleTier tier = RoleTier::Inferred;
    double confidence = 0.0;  // 1.0 for declared roles
    std::string rule;         // id of the rule that assigned it
    std::vector<std::string> evidence;
};

struct Analysis {
    std::string path;
    uint64_t fileSize = 0;
    std::string format;        // "isobmff", "matroska", "mpegts", "riff", "flac"
    std::string formatDetail;  // "MP4 (isom, avc1)", "WebM", "WAVE"
    std::unique_ptr<Node> root;
    std::vector<Stream> streams;
    std::vector<Diagnostic> diagnostics;
    std::vector<Role> roles;
    std::optional<double> containerDurationSec;
    std::map<std::string, std::string> tags;

    int addDiagnostic(Diagnostic d, Node* at = nullptr);
};

[[nodiscard]] const char* toString(StreamKind);
[[nodiscard]] const char* toString(RoleKind);
[[nodiscard]] const char* toString(RoleTier);
[[nodiscard]] const char* toString(Severity);
[[nodiscard]] std::string displayOf(const FieldValue&);

}  // namespace strata
