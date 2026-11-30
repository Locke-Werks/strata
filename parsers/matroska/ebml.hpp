// EBML / Matroska element schema shared by the Matroska parser files.
#pragma once

#include <cstdint>

namespace strata::mkv {

enum class EType : uint8_t { Master, Uint, Int, Float, String, Utf8, Date, Binary };

struct ElementInfo {
    uint32_t id;  // with the vint marker bits, as written in the file
    const char* name;
    EType type;
};

// nullptr for IDs the schema does not know; those are shown as binary.
const ElementInfo* lookup(uint64_t id);
const char* typeName(EType t);

namespace id {
constexpr uint32_t EBML = 0x1A45DFA3, DocType = 0x4282;
constexpr uint32_t Void = 0xEC, CRC32 = 0xBF;
constexpr uint32_t Segment = 0x18538067, SeekHead = 0x114D9B74, Seek = 0x4DBB, SeekID = 0x53AB,
                   SeekPosition = 0x53AC;
constexpr uint32_t Info = 0x1549A966, Tracks = 0x1654AE6B, Cues = 0x1C53BB6B, Chapters = 0x1043A770,
                   Tags = 0x1254C367, Attachments = 0x1941A469, Cluster = 0x1F43B675;
constexpr uint32_t Timestamp = 0xE7, SimpleBlock = 0xA3, BlockGroup = 0xA0, Block = 0xA1,
                   ReferenceBlock = 0xFB, BlockDuration = 0x9B;
}  // namespace id

}  // namespace strata::mkv
