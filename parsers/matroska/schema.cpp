// Element table from the EBML (RFC 8794) and Matroska (RFC 9559) specifications,
// plus the deprecated elements old muxers still write.
#include <unordered_map>

#include "ebml.hpp"

namespace strata::mkv {
namespace {

constexpr EType M = EType::Master, U = EType::Uint, I = EType::Int, F = EType::Float, S = EType::String,
                W = EType::Utf8, D = EType::Date, B = EType::Binary;

constexpr ElementInfo kSchema[] = {
    // EBML header and global elements
    {0x1A45DFA3, "EBML", M}, {0x4286, "EBMLVersion", U}, {0x42F7, "EBMLReadVersion", U},
    {0x42F2, "EBMLMaxIDLength", U}, {0x42F3, "EBMLMaxSizeLength", U}, {0x4282, "DocType", S},
    {0x4287, "DocTypeVersion", U}, {0x4285, "DocTypeReadVersion", U}, {0x4281, "DocTypeExtension", M},
    {0x4283, "DocTypeExtensionName", S}, {0x4284, "DocTypeExtensionVersion", U}, {0xEC, "Void", B},
    {0xBF, "CRC-32", B},
    // Segment, SeekHead
    {0x18538067, "Segment", M}, {0x114D9B74, "SeekHead", M}, {0x4DBB, "Seek", M}, {0x53AB, "SeekID", B},
    {0x53AC, "SeekPosition", U},
    // Info
    {0x1549A966, "Info", M}, {0x73A4, "SegmentUUID", B}, {0x7384, "SegmentFilename", W},
    {0x3CB923, "PrevUUID", B}, {0x3C83AB, "PrevFilename", W}, {0x3EB923, "NextUUID", B},
    {0x3E83BB, "NextFilename", W}, {0x4444, "SegmentFamily", B}, {0x6924, "ChapterTranslate", M},
    {0x69A5, "ChapterTranslateID", B}, {0x69BF, "ChapterTranslateCodec", U},
    {0x69FC, "ChapterTranslateEditionUID", U}, {0x2AD7B1, "TimestampScale", U}, {0x4489, "Duration", F},
    {0x4461, "DateUTC", D}, {0x7BA9, "Title", W}, {0x4D80, "MuxingApp", W}, {0x5741, "WritingApp", W},
    // Cluster
    {0x1F43B675, "Cluster", M}, {0xE7, "Timestamp", U}, {0x5854, "SilentTracks", M},
    {0x58D7, "SilentTrackNumber", U}, {0xA7, "Position", U}, {0xAB, "PrevSize", U},
    {0xA3, "SimpleBlock", B}, {0xA0, "BlockGroup", M}, {0xA1, "Block", B}, {0xA2, "BlockVirtual", B},
    {0x75A1, "BlockAdditions", M}, {0xA6, "BlockMore", M}, {0xA5, "BlockAdditional", B},
    {0xEE, "BlockAddID", U}, {0x9B, "BlockDuration", U}, {0xFA, "ReferencePriority", U},
    {0xFB, "ReferenceBlock", I}, {0xFD, "ReferenceVirtual", I}, {0xA4, "CodecState", B},
    {0x75A2, "DiscardPadding", I}, {0x8E, "Slices", M}, {0xE8, "TimeSlice", M}, {0xCC, "LaceNumber", U},
    {0xCD, "FrameNumber", U}, {0xCB, "BlockAdditionID", U}, {0xCE, "Delay", U}, {0xCF, "SliceDuration", U},
    {0xC8, "ReferenceFrame", M}, {0xC9, "ReferenceOffset", U}, {0xCA, "ReferenceTimestamp", U},
    {0xAF, "EncryptedBlock", B},
    // Tracks
    {0x1654AE6B, "Tracks", M}, {0xAE, "TrackEntry", M}, {0xD7, "TrackNumber", U}, {0x73C5, "TrackUID", U},
    {0x83, "TrackType", U}, {0xB9, "FlagEnabled", U}, {0x88, "FlagDefault", U}, {0x55AA, "FlagForced", U},
    {0x55AB, "FlagHearingImpaired", U}, {0x55AC, "FlagVisualImpaired", U},
    {0x55AD, "FlagTextDescriptions", U}, {0x55AE, "FlagOriginal", U}, {0x55AF, "FlagCommentary", U},
    {0x9C, "FlagLacing", U}, {0x6DE7, "MinCache", U}, {0x6DF8, "MaxCache", U},
    {0x23E383, "DefaultDuration", U}, {0x234E7A, "DefaultDecodedFieldDuration", U},
    {0x23314F, "TrackTimestampScale", F}, {0x537F, "TrackOffset", I}, {0x55EE, "MaxBlockAdditionID", U},
    {0x41E4, "BlockAdditionMapping", M}, {0x41F0, "BlockAddIDValue", U}, {0x41A4, "BlockAddIDName", S},
    {0x41E7, "BlockAddIDType", U}, {0x41ED, "BlockAddIDExtraData", B}, {0x536E, "Name", W},
    {0x22B59C, "Language", S}, {0x22B59D, "LanguageBCP47", S}, {0x86, "CodecID", S},
    {0x63A2, "CodecPrivate", B}, {0x258688, "CodecName", W}, {0x7446, "AttachmentLink", U},
    {0x3A9697, "CodecSettings", W}, {0x3B4040, "CodecInfoURL", S}, {0x26B240, "CodecDownloadURL", S},
    {0xAA, "CodecDecodeAll", U}, {0x6FAB, "TrackOverlay", U}, {0x56AA, "CodecDelay", U},
    {0x56BB, "SeekPreRoll", U}, {0x6624, "TrackTranslate", M}, {0x66A5, "TrackTranslateTrackID", B},
    {0x66BF, "TrackTranslateCodec", U}, {0x66FC, "TrackTranslateEditionUID", U},
    // Video
    {0xE0, "Video", M}, {0x9A, "FlagInterlaced", U}, {0x9D, "FieldOrder", U}, {0x53B8, "StereoMode", U},
    {0x53C0, "AlphaMode", U}, {0x53B9, "OldStereoMode", U}, {0xB0, "PixelWidth", U},
    {0xBA, "PixelHeight", U}, {0x54AA, "PixelCropBottom", U}, {0x54BB, "PixelCropTop", U},
    {0x54CC, "PixelCropLeft", U}, {0x54DD, "PixelCropRight", U}, {0x54B0, "DisplayWidth", U},
    {0x54BA, "DisplayHeight", U}, {0x54B2, "DisplayUnit", U}, {0x54B3, "AspectRatioType", U},
    {0x2EB524, "UncompressedFourCC", B}, {0x2FB523, "GammaValue", F}, {0x2383E3, "FrameRate", F},
    {0x55B0, "Colour", M}, {0x55B1, "MatrixCoefficients", U}, {0x55B2, "BitsPerChannel", U},
    {0x55B3, "ChromaSubsamplingHorz", U}, {0x55B4, "ChromaSubsamplingVert", U},
    {0x55B5, "CbSubsamplingHorz", U}, {0x55B6, "CbSubsamplingVert", U}, {0x55B7, "ChromaSitingHorz", U},
    {0x55B8, "ChromaSitingVert", U}, {0x55B9, "Range", U}, {0x55BA, "TransferCharacteristics", U},
    {0x55BB, "Primaries", U}, {0x55BC, "MaxCLL", U}, {0x55BD, "MaxFALL", U},
    {0x55D0, "MasteringMetadata", M}, {0x55D1, "PrimaryRChromaticityX", F},
    {0x55D2, "PrimaryRChromaticityY", F}, {0x55D3, "PrimaryGChromaticityX", F},
    {0x55D4, "PrimaryGChromaticityY", F}, {0x55D5, "PrimaryBChromaticityX", F},
    {0x55D6, "PrimaryBChromaticityY", F}, {0x55D7, "WhitePointChromaticityX", F},
    {0x55D8, "WhitePointChromaticityY", F}, {0x55D9, "LuminanceMax", F}, {0x55DA, "LuminanceMin", F},
    {0x7670, "Projection", M}, {0x7671, "ProjectionType", U}, {0x7672, "ProjectionPrivate", B},
    {0x7673, "ProjectionPoseYaw", F}, {0x7674, "ProjectionPosePitch", F}, {0x7675, "ProjectionPoseRoll", F},
    // Audio
    {0xE1, "Audio", M}, {0xB5, "SamplingFrequency", F}, {0x78B5, "OutputSamplingFrequency", F},
    {0x9F, "Channels", U}, {0x7D7B, "ChannelPositions", B}, {0x6264, "BitDepth", U}, {0x52F1, "Emphasis", U},
    // Track operations
    {0xE2, "TrackOperation", M}, {0xE3, "TrackCombinePlanes", M}, {0xE4, "TrackPlane", M},
    {0xE5, "TrackPlaneUID", U}, {0xE6, "TrackPlaneType", U}, {0xE9, "TrackJoinBlocks", M},
    {0xED, "TrackJoinUID", U},
    // Content encodings
    {0x6D80, "ContentEncodings", M}, {0x6240, "ContentEncoding", M}, {0x5031, "ContentEncodingOrder", U},
    {0x5032, "ContentEncodingScope", U}, {0x5033, "ContentEncodingType", U},
    {0x5034, "ContentCompression", M}, {0x4254, "ContentCompAlgo", U}, {0x4255, "ContentCompSettings", B},
    {0x5035, "ContentEncryption", M}, {0x47E1, "ContentEncAlgo", U}, {0x47E2, "ContentEncKeyID", B},
    {0x47E7, "ContentEncAESSettings", M}, {0x47E8, "AESSettingsCipherMode", U},
    {0x47E3, "ContentSignature", B}, {0x47E4, "ContentSigKeyID", B}, {0x47E5, "ContentSigAlgo", U},
    {0x47E6, "ContentSigHashAlgo", U},
    // Cues
    {0x1C53BB6B, "Cues", M}, {0xBB, "CuePoint", M}, {0xB3, "CueTime", U}, {0xB7, "CueTrackPositions", M},
    {0xF7, "CueTrack", U}, {0xF1, "CueClusterPosition", U}, {0xF0, "CueRelativePosition", U},
    {0xB2, "CueDuration", U}, {0x5378, "CueBlockNumber", U}, {0xEA, "CueCodecState", U},
    {0xDB, "CueReference", M}, {0x96, "CueRefTime", U}, {0x97, "CueRefCluster", U},
    {0x535F, "CueRefNumber", U}, {0xEB, "CueRefCodecState", U},
    // Attachments
    {0x1941A469, "Attachments", M}, {0x61A7, "AttachedFile", M}, {0x467E, "FileDescription", W},
    {0x466E, "FileName", W}, {0x4660, "FileMediaType", S}, {0x465C, "FileData", B}, {0x46AE, "FileUID", U},
    {0x4675, "FileReferral", B}, {0x4661, "FileUsedStartTime", U}, {0x4662, "FileUsedEndTime", U},
    // Chapters
    {0x1043A770, "Chapters", M}, {0x45B9, "EditionEntry", M}, {0x45BC, "EditionUID", U},
    {0x45BD, "EditionFlagHidden", U}, {0x45DB, "EditionFlagDefault", U}, {0x45DD, "EditionFlagOrdered", U},
    {0x4520, "EditionDisplay", M}, {0x4521, "EditionString", W}, {0x45E4, "EditionLanguageIETF", S},
    {0xB6, "ChapterAtom", M}, {0x73C4, "ChapterUID", U}, {0x5654, "ChapterStringUID", W},
    {0x91, "ChapterTimeStart", U}, {0x92, "ChapterTimeEnd", U}, {0x98, "ChapterFlagHidden", U},
    {0x4598, "ChapterFlagEnabled", U}, {0x6E67, "ChapterSegmentUUID", B}, {0x4588, "ChapterSkipType", U},
    {0x6EBC, "ChapterSegmentEditionUID", U}, {0x63C3, "ChapterPhysicalEquiv", U},
    {0x8F, "ChapterTrack", M}, {0x89, "ChapterTrackUID", U}, {0x80, "ChapterDisplay", M},
    {0x85, "ChapString", W}, {0x437C, "ChapLanguage", S}, {0x437D, "ChapLanguageBCP47", S},
    {0x437E, "ChapCountry", S}, {0x6944, "ChapProcess", M}, {0x6955, "ChapProcessCodecID", U},
    {0x450D, "ChapProcessPrivate", B}, {0x6911, "ChapProcessCommand", M}, {0x6922, "ChapProcessTime", U},
    {0x6933, "ChapProcessData", B},
    // Tags
    {0x1254C367, "Tags", M}, {0x7373, "Tag", M}, {0x63C0, "Targets", M}, {0x68CA, "TargetTypeValue", U},
    {0x63CA, "TargetType", S}, {0x63C5, "TagTrackUID", U}, {0x63C9, "TagEditionUID", U},
    {0x63C4, "TagChapterUID", U}, {0x63C6, "TagAttachmentUID", U}, {0x67C8, "SimpleTag", M},
    {0x45A3, "TagName", W}, {0x447A, "TagLanguage", S}, {0x447B, "TagLanguageBCP47", S},
    {0x4484, "TagDefault", U}, {0x44B4, "TagDefaultBogus", U}, {0x4487, "TagString", W},
    {0x4485, "TagBinary", B},
};

}  // namespace

const ElementInfo* lookup(uint64_t id) {
    static const auto table = [] {
        std::unordered_map<uint64_t, const ElementInfo*> m;
        for (const auto& e : kSchema) m.emplace(e.id, &e);
        return m;
    }();
    auto it = table.find(id);
    return it == table.end() ? nullptr : it->second;
}

const char* typeName(EType t) {
    switch (t) {
        case EType::Master: return "master";
        case EType::Uint: return "uint";
        case EType::Int: return "int";
        case EType::Float: return "float";
        case EType::String: return "string";
        case EType::Utf8: return "utf8";
        case EType::Date: return "date";
        case EType::Binary: return "binary";
    }
    return "binary";
}

}  // namespace strata::mkv
