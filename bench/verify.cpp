// verify <original.mcap> <repacked.mcap> [--large-threshold N]
// Checks that a repacked file has the content of the original and the layout of SPEC.md.
// Prints one line for each check. Exit 0: all checks passed. 1: a check failed. 2: wrong usage or unreadable file.
#define MCAP_IMPLEMENTATION
#include <mcap/crc32.hpp>
#include <mcap/reader.hpp>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <sys/wait.h>

namespace {

// Chained 64-bit hash. For a fixed word each step is a bijection of the state, and for a fixed state a bijection of
// the word, so a change of one word always changes the result. Not cryptographic: it finds faults, not attacks.
struct Hash {
  uint64_t h = 0x9E3779B97F4A7C15ULL;

  void word(uint64_t w) {
    h = (h ^ w) * 0xD6E8FEB86659FD93ULL;
    h ^= h >> 32;
  }
  void bytes(const std::byte* p, uint64_t n) {
    word(n);
    for (; n >= 8; p += 8, n -= 8) {
      uint64_t w;
      std::memcpy(&w, p, 8);
      word(w);
    }
    uint64_t last = 0;
    if (n) {
      std::memcpy(&last, p, n);
    }
    word(last);
  }
};

uint64_t hashOf(const mcap::Message& m) {
  Hash hash;
  hash.word(m.logTime);
  hash.word(m.publishTime);
  hash.word(m.sequence);
  hash.bytes(m.data, m.dataSize);
  return hash.h;
}

struct Stream {  // the messages of one channel, in file order
  uint64_t count = 0;
  Hash hash;
  uint64_t sum = 0;  // of the hash of each message: does not depend on the order
  uint64_t atMaxTime = 0, sumAtMaxTime = 0;  // the messages with the log time UINT64_MAX
  bool operator==(const Stream& other) const {
    return count == other.count && hash.h == other.hash.h;
  }
};

struct Layout {
  uint64_t chunks = 0, uncompressed = 0, large = 0;
  uint64_t outside = 0;     // messages that are in no chunk
  uint64_t notOne = 0;      // chunks that do not hold exactly one channel
  uint64_t largeMixed = 0;  // chunks where a large message is not alone
  uint64_t noCrc = 0;
  uint64_t otherCompression = 0;  // not zstd and not none
};

// The content of a record, byte for byte. So every field counts, also the order of the pairs in a metadata map.
using Bytes = std::string;

struct Channel {
  Bytes bytes;
  std::string topic;
  Bytes fields, rest;                                 // before and after the metadata
  std::map<std::string, std::vector<std::string>> pairs;  // the metadata; the values of one key keep their order
  bool operator==(const Channel& other) const {
    return bytes == other.bytes;
  }
};

struct Contents {
  std::string profile, library;
  uint64_t messages = 0;
  std::map<mcap::SchemaId, Bytes> schemas;
  std::map<mcap::ChannelId, Channel> channels;
  std::map<mcap::ChannelId, Stream> streams;
  std::vector<std::pair<std::string, Bytes>> metadata;        // name, content; in file order
  std::vector<std::pair<std::string, uint64_t>> attachments;  // name, hash of the content; in file order
  Layout layout;
  std::map<std::string, std::vector<std::string>> problems;  // check -> faults of the indexes and the summary
};

[[noreturn]] void unreadable(const std::string& path, const std::string& why) {
  std::cout << "FAIL readable: " << path << ": " << why << "\n";
  std::exit(2);
}

class Scanner {
public:
  // repacked: this is the output of the converter. Then a second definition must have the same bytes as the first one.
  Scanner(std::string path, uint64_t threshold, bool repacked)
      : path_(std::move(path)), threshold_(threshold), repacked_(repacked) {}

  Contents scan() {
    std::FILE* file = std::fopen(path_.c_str(), "rb");
    if (!file) {
      unreadable(path_, std::strerror(errno));
    }
    mcap::FileReader source(file);
    if (source.size() < 2 * sizeof(mcap::Magic)) {
      unreadable(path_, "too short");
    }
    std::byte* magic = nullptr;
    for (const uint64_t offset : {uint64_t(0), source.size() - sizeof(mcap::Magic)}) {
      if (source.read(&magic, offset, sizeof(mcap::Magic)) != sizeof(mcap::Magic) ||
          std::memcmp(magic, mcap::Magic, sizeof(mcap::Magic)) != 0) {
        unreadable(path_, "no magic bytes at offset " + std::to_string(offset));
      }
    }
    updateCrc(reinterpret_cast<const std::byte*>(mcap::Magic), sizeof(mcap::Magic));
    mcap::RecordReader records(source, sizeof(mcap::Magic), source.size() - sizeof(mcap::Magic));
    bool footer = false;
    while (const auto record = records.next()) {
      if (footer) {
        unreadable(path_, "a record after the footer");
      }
      footer = record->opcode == mcap::OpCode::Footer;
      structure(*record, records.curRecordOffset());
      sections(*record, records.curRecordOffset());
      if (record->opcode != mcap::OpCode::MessageIndex) {
        finishMessageIndexes();
      }
      if (record->opcode == mcap::OpCode::Chunk) {
        chunk(*record, records.curRecordOffset());
      } else {
        top(*record, records.curRecordOffset());
      }
    }
    check(records.status());
    if (!footer) {
      unreadable(path_, "the file does not end with a footer");
    }
    std::fclose(file);
    checkSummary();
    return std::move(c_);
  }

private:
  void check(const mcap::Status& s) const {
    if (!s.ok()) {
      unreadable(path_, s.message);
    }
  }

  template <class Map, class Value>
  void define(Map& map, typename Map::key_type id, Value value, const char* what) {
    const auto [it, added] = map.emplace(id, value);
    if (!added && !(it->second == value) && (repacked_ || !sameMeaning(it->second, value))) {
      unreadable(path_, std::string(what) + " " + std::to_string(id) + " has two different definitions");
    }
  }

  // Two definitions of one id in the original. The metadata keys of a channel can be in another order in the second one
  // (the Go tools do this). The first one counts, and the repacked file must have its bytes.
  static bool sameMeaning(const Bytes&, const Bytes&) {
    return false;
  }
  static bool sameMeaning(const Channel& a, const Channel& b) {
    return a.fields == b.fields && a.pairs == b.pairs && a.rest == b.rest;
  }

  Channel channelOf(const mcap::Record& r, const std::string& topic) const {
    Channel c{bytesOf(r), topic, {}, {}, {}};
    const auto text = [&](uint64_t offset) {
      std::string value;
      check(mcap::internal::ParseString(r.data + offset, r.dataSize - offset, &value));
      return value;
    };
    uint64_t offset = 4 + 4 + topic.size();
    offset += 4 + text(offset).size();
    const uint64_t end = offset + 4 + text(offset).size();
    c.fields = c.bytes.substr(0, offset);
    c.rest = c.bytes.substr(end);
    for (offset += 4; offset < end;) {
      const std::string key = text(offset);
      offset += 4 + key.size();
      const std::string value = text(offset);
      offset += 4 + value.size();
      c.pairs[key].push_back(value);
    }
    return c;
  }

  void problem(const std::string& check, const std::string& what) {
    c_.problems[check].push_back(what);
  }

  void updateCrc(const std::byte* data, uint64_t size) {
    crc_ = mcap::internal::crc32Update(crc_, data, size);
  }

  void checkCrc(const std::string& check, uint32_t expected) {
    const uint32_t found = mcap::internal::crc32Final(crc_);
    if (found != expected) {
      problem(check, expected == 0 ? "there is no CRC" : "the CRC is wrong");
    }
  }

  // The number, the place and the size of the records. `known` = the size of the fields that this program knows.
  void structure(const mcap::Record& r, uint64_t offset) {
    const auto fault = [&](const std::string& what) {
      problem("structure", what + ": opcode " + std::to_string(int(r.opcode)) + " at " + std::to_string(offset));
    };
    const auto u32 = [&](uint64_t at) -> uint64_t {  // 0 if the record is too short: then its parser stops
      return at + 4 <= r.dataSize ? mcap::internal::ParseUint32(r.data + at) : 0;
    };
    if ((r.opcode == mcap::OpCode::Header) != (offset == sizeof(mcap::Magic))) {
      fault("not one header at the start");
    }
    uint64_t known = r.dataSize;
    switch (r.opcode) {
      case mcap::OpCode::Header:
        known = 4 + u32(0);
        known += 4 + u32(known);
        break;
      case mcap::OpCode::Chunk:
        known = 28 + 4 + u32(28);
        known += 8 + (known + 8 <= r.dataSize ? mcap::internal::ParseUint64(r.data + known) : 0);
        break;
      case mcap::OpCode::MessageIndex:
        known = 6 + u32(2);
        break;
      case mcap::OpCode::ChunkIndex:
        known = 36 + u32(32) + 8;
        known += 4 + u32(known) + 8 + 8;
        break;
      case mcap::OpCode::AttachmentIndex:
        known = 40 + 4 + u32(40);
        known += 4 + u32(known);
        break;
      case mcap::OpCode::Statistics:
        known = 46 + u32(42);
        break;
      case mcap::OpCode::MetadataIndex:
        known = 16 + 4 + u32(16);
        break;
      case mcap::OpCode::SummaryOffset:
        known = 17;
        break;
      case mcap::OpCode::DataEnd:
        known = 4;
        break;
      default:  // compared byte for byte, or a footer: its parser wants the exact size
        break;
    }
    if (known != r.dataSize) {
      fault("unknown bytes at the end of a record");
    }
    const bool data = r.opcode == mcap::OpCode::Message || r.opcode == mcap::OpCode::Chunk ||
                      r.opcode == mcap::OpCode::MessageIndex || r.opcode == mcap::OpCode::Attachment ||
                      r.opcode == mcap::OpCode::Metadata || r.opcode == mcap::OpCode::DataEnd;
    if (data && summaryStart_ != 0) {
      fault("a record of the data section after the DataEnd record");
    }
  }

  // The CRCs of the data section and of the summary, and the groups of records in the summary.
  void sections(const mcap::Record& r, uint64_t offset) {
    if (r.opcode == mcap::OpCode::DataEnd) {
      mcap::DataEnd v{};
      check(mcap::McapReader::ParseDataEnd(r, &v));
      checkCrc("data-crc", v.dataSectionCrc);
      crc_ = mcap::internal::CRC32_INIT;
      summaryStart_ = offset + r.recordSize();
      return;
    }
    std::byte head[9];
    std::memcpy(head, &r.opcode, 1);
    std::memcpy(head + 1, &r.dataSize, 8);
    updateCrc(head, sizeof(head));
    if (r.opcode == mcap::OpCode::Footer) {
      mcap::Footer v;
      check(mcap::McapReader::ParseFooter(r, &v));
      updateCrc(r.data, 16);
      checkCrc("summary-crc", v.summaryCrc);
      if (v.summaryStart != summaryStart_ || v.summaryOffsetStart != summaryOffsetStart_) {
        problem("summary-offsets", "the footer does not lead to the summary");
      }
      return;
    }
    updateCrc(r.data, r.dataSize);
    if (summaryStart_ == 0) {
      return;
    }
    if (r.opcode == mcap::OpCode::SummaryOffset) {
      mcap::SummaryOffset v;
      check(mcap::McapReader::ParseSummaryOffset(r, &v));
      groupOffsets_.push_back({v.groupOpCode, v.groupStart, v.groupLength});
      if (summaryOffsetStart_ == 0) {
        summaryOffsetStart_ = offset;
      }
    } else {
      if (summaryOffsetStart_ != 0) {
        problem("summary-offsets", "the record at " + std::to_string(offset) + " is after the first summary offset");
      }
      if (groups_.empty() || std::get<0>(groups_.back()) != r.opcode) {
        groups_.push_back({r.opcode, offset, 0});
      }
      std::get<2>(groups_.back()) += r.recordSize();
      if (r.opcode == mcap::OpCode::Schema || r.opcode == mcap::OpCode::Channel) {
        (r.opcode == mcap::OpCode::Schema ? summarySchemas_ : summaryChannels_)
          .insert(mcap::internal::ParseUint16(r.data));
      }
    }
  }

  void messageIndex(const mcap::Record& r, uint64_t offset) {
    mcap::MessageIndex v;
    check(mcap::McapReader::ParseMessageIndex(r, &v));
    if (chunks_.empty()) {
      problem("message-index", "a message index before the first chunk");
      return;
    }
    mcap::ChunkIndex& chunk = chunks_.back();
    chunk.messageIndexLength += r.recordSize();
    if (!chunk.messageIndexOffsets.emplace(v.channelId, offset).second) {
      problem("message-index", "two message indexes of one channel for the chunk at " +
                                 std::to_string(chunk.chunkStartOffset));
    }
    const auto messages = chunkMessageOffsets_.find(v.channelId);
    if (messages == chunkMessageOffsets_.end()) {
      problem("message-index", "the message index at " + std::to_string(offset) + " is for channel " +
                                 std::to_string(v.channelId) + ", which has no message in the chunk before it");
      return;
    }
    if (messages->second != v.records) {
      problem("message-index", "the message index at " + std::to_string(offset) + " does not lead to the messages of " +
                                 "channel " + std::to_string(v.channelId));
    }
    chunkMessageOffsets_.erase(messages);
  }

  // Called at the first record after the message indexes of a chunk.
  void finishMessageIndexes() {
    for (const auto& entry : chunkMessageOffsets_) {
      problem("message-index", "no message index of channel " + std::to_string(entry.first) + " for the chunk at " +
                                 std::to_string(chunks_.back().chunkStartOffset));
    }
    chunkMessageOffsets_.clear();
  }

  // Each index must be equal to the one that belongs to the records found in the file. So it leads to the right record.
  template <class Index, class Tie>
  void compareIndexes(const std::string& name, const std::vector<Index>& expected, const std::vector<Index>& found,
                      Tie tie) {
    if (expected.size() != found.size()) {
      problem(name, std::to_string(found.size()) + " indexes for " + std::to_string(expected.size()) + " records");
      return;
    }
    for (size_t i = 0; i < expected.size(); ++i) {
      if (tie(expected[i]) != tie(found[i])) {
        problem(name, "index " + std::to_string(i) + " does not agree with its record");
      }
    }
  }

  void checkSummary() {
    std::sort(chunkIndexes_.begin(), chunkIndexes_.end(),
              [](const auto& x, const auto& y) { return x.chunkStartOffset < y.chunkStartOffset; });
    compareIndexes("chunk-index", chunks_, chunkIndexes_, [](const mcap::ChunkIndex& i) {
      return std::tie(i.messageStartTime, i.messageEndTime, i.chunkStartOffset, i.chunkLength, i.messageIndexOffsets,
                      i.messageIndexLength, i.compression, i.compressedSize, i.uncompressedSize);
    });
    compareIndexes("attachment-index", attachments_, attachmentIndexes_, [](const mcap::AttachmentIndex& i) {
      return std::tie(i.offset, i.length, i.logTime, i.createTime, i.dataSize, i.name, i.mediaType);
    });
    compareIndexes("metadata-index", metadata_, metadataIndexes_,
                   [](const mcap::MetadataIndex& i) { return std::tie(i.offset, i.length, i.name); });

    std::sort(groups_.begin(), groups_.end());
    std::sort(groupOffsets_.begin(), groupOffsets_.end());
    const bool split = std::adjacent_find(groups_.begin(), groups_.end(), [](const Group& a, const Group& b) {
                         return std::get<0>(a) == std::get<0>(b);
                       }) != groups_.end();
    if (split || groupOffsets_ != groups_) {
      problem("summary-offsets", "the summary offsets do not lead to the groups of the summary");
    }
    for (const auto& entry : c_.schemas) {
      if (!summarySchemas_.count(entry.first)) {
        problem("summary", "schema " + std::to_string(entry.first) + " is not in the summary");
      }
    }
    for (const auto& entry : c_.channels) {
      if (!summaryChannels_.count(entry.first)) {
        problem("summary", "channel " + std::to_string(entry.first) + " is not in the summary");
      }
    }

    if (statistics_.size() != 1) {
      problem("statistics", std::to_string(statistics_.size()) + " statistics records");
      return;
    }
    const mcap::Statistics& s = statistics_[0];
    std::map<mcap::ChannelId, uint64_t> expected, counts;
    for (const auto& [id, stream] : c_.streams) {
      expected[id] = stream.count;
    }
    for (const auto& [id, count] : s.channelMessageCounts) {
      if (count != 0) {
        counts[id] = count;
      }
      if (!c_.channels.count(id)) {
        problem("statistics", "they name the channel " + std::to_string(id) + ", which does not exist");
      }
    }
    const auto equal = [this](const char* what, uint64_t found, uint64_t statistics) {
      if (found != statistics) {
        problem("statistics", std::string(what) + ": " + std::to_string(statistics) + ", the file has " +
                                std::to_string(found));
      }
    };
    equal("messages", c_.messages, s.messageCount);
    equal("schemas", c_.schemas.size(), s.schemaCount);
    equal("channels", c_.channels.size(), s.channelCount);
    equal("attachments", c_.attachments.size(), s.attachmentCount);
    equal("metadata records", c_.metadata.size(), s.metadataCount);
    equal("chunks", chunks_.size(), s.chunkCount);
    equal("first log time", c_.messages ? firstTime_ : 0, s.messageStartTime);
    equal("last log time", lastTime_, s.messageEndTime);
    if (counts != expected) {
      problem("statistics", "the message counts per channel are wrong");
    }
  }

  static Bytes bytesOf(const mcap::Record& r) {
    return Bytes(reinterpret_cast<const char*>(r.data), r.dataSize);
  }

  void top(const mcap::Record& r, uint64_t offset) {
    switch (r.opcode) {
      case mcap::OpCode::Header: {
        mcap::Header v;
        check(mcap::McapReader::ParseHeader(r, &v));
        c_.profile = v.profile;
        c_.library = v.library;
        break;
      }
      case mcap::OpCode::Metadata: {
        mcap::Metadata v;
        check(mcap::McapReader::ParseMetadata(r, &v));
        c_.metadata.emplace_back(v.name, bytesOf(r));
        metadata_.emplace_back(v, offset).length = r.recordSize();
        break;
      }
      case mcap::OpCode::Attachment: {
        mcap::Attachment v;
        check(mcap::McapReader::ParseAttachment(r, &v));
        Hash h;
        h.bytes(r.data, r.dataSize);
        c_.attachments.emplace_back(v.name, h.h);
        attachments_.emplace_back(v, offset).length = r.recordSize();
        break;
      }
      case mcap::OpCode::MessageIndex:
        messageIndex(r, offset);
        break;
      case mcap::OpCode::ChunkIndex:
        check(mcap::McapReader::ParseChunkIndex(r, &chunkIndexes_.emplace_back()));
        if (chunkIndexes_.back().messageIndexOffsets.size() != mcap::internal::ParseUint32(r.data + 32) / 10) {
          problem("chunk-index", "the chunk index at " + std::to_string(offset) + " names a channel twice");
        }
        break;
      case mcap::OpCode::AttachmentIndex:
        check(mcap::McapReader::ParseAttachmentIndex(r, &attachmentIndexes_.emplace_back()));
        break;
      case mcap::OpCode::MetadataIndex:
        check(mcap::McapReader::ParseMetadataIndex(r, &metadataIndexes_.emplace_back()));
        break;
      case mcap::OpCode::Statistics:
        check(mcap::McapReader::ParseStatistics(r, &statistics_.emplace_back()));
        if (statistics_.back().channelMessageCounts.size() != mcap::internal::ParseUint32(r.data + 42) / 10) {
          problem("statistics", "they name a channel twice");
        }
        break;
      case mcap::OpCode::Footer:
      case mcap::OpCode::SummaryOffset:
      case mcap::OpCode::DataEnd:
        break;  // see sections()
      case mcap::OpCode::Message:
        ++c_.layout.outside;
        content(r, offset);
        chunkMessageOffsets_.clear();
        break;
      default:
        content(r, offset);
    }
  }

  // Records that can be inside or outside a chunk.
  void content(const mcap::Record& r, uint64_t offset) {
    if (r.opcode == mcap::OpCode::Schema) {
      mcap::Schema v;
      check(mcap::McapReader::ParseSchema(r, &v));
      define(c_.schemas, v.id, bytesOf(r), "schema");
    } else if (r.opcode == mcap::OpCode::Channel) {
      mcap::Channel v;
      check(mcap::McapReader::ParseChannel(r, &v));
      define(c_.channels, v.id, channelOf(r, v.topic), "channel");
    } else if (r.opcode == mcap::OpCode::Message) {
      mcap::Message v;
      check(mcap::McapReader::ParseMessage(r, &v));
      ++c_.messages;
      Stream& s = c_.streams[v.channelId];
      ++s.count;
      const uint64_t hash = hashOf(v);
      s.hash.word(hash);
      s.sum += hash;
      if (v.logTime == mcap::MaxTime) {
        ++s.atMaxTime;
        s.sumAtMaxTime += hash;
      }
      chunkMessageOffsets_[v.channelId].emplace_back(v.logTime, offset);
      chunkFirstTime_ = std::min(chunkFirstTime_, v.logTime);
      chunkLastTime_ = std::max(chunkLastTime_, v.logTime);
      firstTime_ = std::min(firstTime_, v.logTime);
      lastTime_ = std::max(lastTime_, v.logTime);
      ++chunkMessages_;
      chunkLarge_ += v.dataSize >= threshold_;
    } else {
      unreadable(path_, "a record with the unexpected opcode " + std::to_string(int(r.opcode)) + " at offset " +
                          std::to_string(offset));
    }
  }

  void chunk(const mcap::Record& r, uint64_t offset) {
    mcap::Chunk v;
    check(mcap::McapReader::ParseChunk(r, &v));
    const std::byte* data = v.records;
    if (v.compression == "zstd") {
      check(mcap::ZStdReader::DecompressAll(v.records, v.compressedSize, v.uncompressedSize, &buffer_));
      data = buffer_.data();
    } else if (v.compression == "lz4") {
      check(lz4_.decompressAll(v.records, v.compressedSize, v.uncompressedSize, &buffer_));
      data = buffer_.data();
    } else if (!v.compression.empty()) {
      unreadable(path_, "unknown compression " + v.compression);
    }
    if (v.uncompressedCrc != 0 &&
        mcap::internal::crc32Final(mcap::internal::crc32Update(mcap::internal::CRC32_INIT, data,
                                                               v.uncompressedSize)) != v.uncompressedCrc) {
      unreadable(path_, "wrong CRC in chunk " + std::to_string(c_.layout.chunks));
    }

    chunkFirstTime_ = mcap::MaxTime;
    chunkLastTime_ = 0;
    chunkMessages_ = chunkLarge_ = 0;
    mcap::BufferReader buffer;
    buffer.reset(data, v.uncompressedSize, v.uncompressedSize);
    mcap::RecordReader records(buffer, 0, v.uncompressedSize);
    while (const auto record = records.next()) {
      content(*record, records.curRecordOffset());
    }
    check(records.status());
    if (v.messageStartTime != (chunkMessages_ ? chunkFirstTime_ : 0) || v.messageEndTime != chunkLastTime_) {
      problem("chunk-index", "the chunk at " + std::to_string(offset) + " has a wrong time range");
    }
    mcap::ChunkIndex& facts = chunks_.emplace_back();  // the message indexes are added when they are read
    facts.messageStartTime = v.messageStartTime;
    facts.messageEndTime = v.messageEndTime;
    facts.chunkStartOffset = offset;
    facts.chunkLength = r.recordSize();
    facts.messageIndexLength = 0;
    facts.compression = v.compression;
    facts.compressedSize = v.compressedSize;
    facts.uncompressedSize = v.uncompressedSize;

    Layout& l = c_.layout;
    ++l.chunks;
    l.uncompressed += v.compression.empty();
    l.noCrc += v.uncompressedCrc == 0;
    l.otherCompression += !v.compression.empty() && v.compression != "zstd";
    l.large += chunkLarge_;
    l.notOne += chunkMessageOffsets_.size() != 1;
    l.largeMixed += chunkLarge_ > 0 && chunkMessages_ > 1;
  }

  std::string path_;
  uint64_t threshold_;
  bool repacked_;
  Contents c_;
  mcap::ByteArray buffer_;
  mcap::LZ4Reader lz4_;
  uint64_t chunkMessages_ = 0, chunkLarge_ = 0;
  mcap::Timestamp chunkFirstTime_ = 0, chunkLastTime_ = 0, firstTime_ = mcap::MaxTime, lastTime_ = 0;
  // Of the current chunk, by channel: log time and offset of each message, until its message index is read.
  std::map<mcap::ChannelId, std::vector<std::pair<mcap::Timestamp, mcap::ByteOffset>>> chunkMessageOffsets_;

  uint32_t crc_ = mcap::internal::CRC32_INIT;
  uint64_t summaryStart_ = 0, summaryOffsetStart_ = 0;
  using Group = std::tuple<mcap::OpCode, uint64_t, uint64_t>;  // opcode, start, length
  std::vector<Group> groups_;
  std::vector<Group> groupOffsets_;
  std::set<uint16_t> summarySchemas_, summaryChannels_;
  // What the indexes must be, made from the records of the file; then the indexes that the summary has.
  std::vector<mcap::ChunkIndex> chunks_, chunkIndexes_;
  std::vector<mcap::AttachmentIndex> attachments_, attachmentIndexes_;
  std::vector<mcap::MetadataIndex> metadata_, metadataIndexes_;
  std::vector<mcap::Statistics> statistics_;
};

// Reads the file as a consumer does: the summary only, then all messages in log time order through the indexes. Compares
// them with the messages that the linear scan found. Returns the faults.
std::vector<std::string> readThroughIndexes(const std::string& path, const Contents& linear) {
  std::vector<std::string> faults;
  const auto onProblem = [&](const mcap::Status& s) { faults.push_back(s.message); };
  mcap::McapReader reader;
  if (const auto s = reader.open(path); !s.ok()) {
    return {s.message};
  }
  if (const auto s = reader.readSummary(mcap::ReadSummaryMethod::NoFallbackScan, onProblem); !s.ok()) {
    return {"readSummary: " + s.message};
  }
  std::map<mcap::ChannelId, Stream> streams;
  if (linear.messages != 0) {  // the reader refuses to read in time order when there are no message indexes
    mcap::ReadMessageOptions options;
    options.readOrder = mcap::ReadMessageOptions::ReadOrder::LogTimeOrder;
    mcap::Timestamp last = 0;
    bool ordered = true;
    for (const auto& view : reader.readMessages(onProblem, options)) {
      Stream& s = streams[view.message.channelId];
      ++s.count;
      s.sum += hashOf(view.message);
      ordered = ordered && view.message.logTime >= last;
      last = view.message.logTime;
    }
    if (!ordered) {
      faults.push_back("the messages do not come in log time order");
    }
  }
  std::set<mcap::ChannelId> ids;
  for (const auto* map : {&std::as_const(streams), &linear.streams}) {
    for (const auto& entry : *map) {
      ids.insert(entry.first);
    }
  }
  for (const auto id : ids) {
    const auto it = linear.streams.find(id);
    Stream expected = it == linear.streams.end() ? Stream{} : it->second;
    // The end time of the reader is exclusive, so it cannot give a message with the log time UINT64_MAX.
    expected.count -= expected.atMaxTime;
    expected.sum -= expected.sumAtMaxTime;
    const Stream& found = streams[id];
    if (found.count != expected.count || found.sum != expected.sum) {
      faults.push_back("channel " + std::to_string(id) + ": " + std::to_string(found.count) + " messages, the file has " +
                       std::to_string(expected.count) + (found.count == expected.count ? ", with other content" : ""));
    }
  }
  return faults;
}

bool allOk = true;

void report(bool ok, const std::string& name, const std::string& detail) {
  std::cout << (ok ? "OK   " : "FAIL ") << name << ": " << detail << "\n";
  allOk = allOk && ok;
}

// Prints up to 5 lines of differences between two maps.
template <class Map, class Describe>
void compareMaps(const std::string& name, const Map& a, const Map& b, Describe describe) {
  std::string diff;
  uint64_t n = 0;
  const auto note = [&](const std::string& s) {
    if (++n <= 5) {
      diff += "\n       " + s;
    }
  };
  for (const auto& [key, value] : a) {
    const auto it = b.find(key);
    if (it == b.end()) {
      note(describe(key, value) + ": missing in the repacked file");
    } else if (it->second != value) {
      note(describe(key, value) + ": different in the repacked file: " + describe(key, it->second));
    }
  }
  for (const auto& [key, value] : b) {
    if (!a.count(key)) {
      note(describe(key, value) + ": only in the repacked file");
    }
  }
  report(n == 0, name, n == 0 ? std::to_string(a.size()) + " equal" : std::to_string(n) + " differences" + diff);
}

// Compares two lists of named records, in file order.
template <class Value>
void compareLists(const std::string& name, const std::vector<std::pair<std::string, Value>>& a,
                  const std::vector<std::pair<std::string, Value>>& b) {
  size_t i = 0;
  while (i < a.size() && i < b.size() && a[i] == b[i]) {
    ++i;
  }
  const bool ok = i == a.size() && i == b.size();
  report(ok, name,
         std::to_string(a.size()) + " and " + std::to_string(b.size()) + " records" +
           (ok ? "" : ", the first difference is at record " + std::to_string(i)));
}

std::string shellQuote(const std::string& s) {
  std::string out = "'";
  for (const char c : s) {
    out += c == '\'' ? std::string("'\\''") : std::string(1, c);
  }
  return out + "'";
}

void doctor(const std::string& path) {
  const char* env = std::getenv("MCAP_CLI");
  const std::string cli = env ? env : "mcap";
  std::FILE* pipe = popen((shellQuote(cli) + " doctor " + shellQuote(path) + " 2>&1").c_str(), "r");
  if (!pipe) {
    report(false, "doctor", "cannot start " + cli);
    return;
  }
  uint64_t lines = 0;
  std::string head;
  char buf[4096];
  while (std::fgets(buf, sizeof(buf), pipe)) {
    if (++lines <= 5) {
      head += std::string("\n       ") + buf;
      while (!head.empty() && head.back() == '\n') {
        head.pop_back();
      }
    }
  }
  const int st = pclose(pipe);
  const int code = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
  report(code == 0, "doctor",
         "exit code " + std::to_string(code) + ", " + std::to_string(lines) + " lines of output" +
           (code == 0 ? "" : head));
}

}  // namespace

int main(int argc, char** argv) {
  std::vector<std::string> files;
  uint64_t threshold = 100000;
  bool usage = false;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--large-threshold" && i + 1 < argc) {
      char* end = nullptr;
      threshold = std::strtoull(argv[++i], &end, 10);
      usage = usage || end == argv[i] || *end != '\0';
    } else if (arg.rfind("--", 0) == 0) {
      usage = true;
    } else {
      files.push_back(arg);
    }
  }
  if (usage || files.size() != 2) {
    std::cerr << "usage: verify <original.mcap> <repacked.mcap> [--large-threshold N]\n";
    return 2;
  }

  const Contents a = Scanner(files[0], threshold, false).scan();
  const Contents b = Scanner(files[1], threshold, true).scan();
  const Layout& l = b.layout;
  const auto n = [](uint64_t v) { return std::to_string(v); };

  report(a.messages == b.messages, "message-count", n(a.messages) + " in the original, " + n(b.messages) + " repacked");
  const auto topicOf = [&](mcap::ChannelId id) {
    const auto it = a.channels.find(id);
    return "channel " + n(id) + " " + (it == a.channels.end() ? "<undefined>" : it->second.topic);
  };
  compareMaps("messages", a.streams, b.streams, [&](auto id, const Stream& s) {
    return topicOf(id) + " (" + n(s.count) + " messages, hash " + n(s.hash.h) + ")";
  });
  compareMaps("schemas", a.schemas, b.schemas,
              [&](auto id, const Bytes& s) { return "schema " + n(id) + " (" + n(s.size()) + " bytes)"; });
  compareMaps("channels", a.channels, b.channels, [&](auto id, const Channel& c) {
    return "channel " + n(id) + " " + c.topic + " (" + n(c.bytes.size()) + " bytes)";
  });
  compareLists("metadata", a.metadata, b.metadata);
  compareLists("attachments", a.attachments, b.attachments);
  report(a.profile == b.profile, "profile", "'" + a.profile + "' and '" + b.profile + "'");
  const std::string library = a.library + (a.library.empty() ? "" : "; ") + "repacked by mcap-repack";
  report(b.library == library, "library", "'" + b.library + "', expected '" + library + "'");

  report(l.outside == 0, "layout-all-in-chunks", n(l.outside) + " messages outside a chunk");
  report(l.notOne == 0, "layout-one-channel",
         n(l.notOne) + " of " + n(l.chunks) + " chunks do not hold exactly one channel");
  report(l.largeMixed == 0, "layout-large-alone",
         n(l.largeMixed) + " chunks hold a large message and other messages (" + n(l.large) + " large messages)");
  report(l.otherCompression == 0, "layout-compression",
         n(l.otherCompression) + " of " + n(l.chunks) + " chunks are compressed with something else than zstd");
  report(l.noCrc == 0, "chunk-crc",
         n(l.noCrc) + " of " + n(l.chunks) + " chunks have no CRC (" + n(l.uncompressed) + " are not compressed)");

  auto problems = b.problems;
  if (auto faults = readThroughIndexes(files[1], b); !faults.empty()) {
    problems["indexed-read"] = std::move(faults);
  }
  for (const char* name : {"structure", "data-crc", "summary-crc", "message-index", "chunk-index", "attachment-index",
                           "metadata-index", "summary-offsets", "summary", "statistics",
                           "indexed-read"}) {
    const auto it = problems.find(name);
    std::string detail = "correct";
    if (it != problems.end()) {
      detail = n(it->second.size()) + " faults";
      for (size_t i = 0; i < std::min<size_t>(it->second.size(), 5); ++i) {
        detail += "\n       " + it->second[i];
      }
    }
    report(it == problems.end(), name, detail);
  }
  std::cout.flush();
  doctor(files[1]);
  std::cout << (allOk ? "PASS\n" : "FAILED\n");
  return allOk ? 0 : 1;
}
