// mcap-repack: rewrites an MCAP file with one channel per chunk. The contract is ../SPEC.md.
//
// The records are written with the static serializers of mcap::McapWriter, not with a McapWriter object: the object
// renumbers schemas and channels, cuts chunks by its own size rule and knows only five zstd levels.

#define MCAP_IMPLEMENTATION
#include <mcap/reader.hpp>
#include <mcap/writer.hpp>  // also gives crc32.hpp, which has no include guard

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <list>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

namespace {

namespace fs = std::filesystem;
using Writer = mcap::McapWriter;

constexpr size_t MaxBatchMessages = 8192;       // SPEC rule 3
constexpr uint64_t MaxSizeOption = 1ull << 30;  // for the options in bytes
constexpr uint64_t MaxChunkBytes = mcap::McapReader::MaxChunkUncompressedSize;  // the readers refuse a larger chunk
constexpr const char* RecoverHint = " To repair a recording that was cut off: mcap recover <file> -o <fixed>";

struct Options {
  std::string input;
  std::string output;
  uint64_t largeThreshold = 100'000;
  uint64_t batchBytes = 100'000;
  int zstdLevel = 1;
  uint64_t runBytes = 8'388'608;  // 0 = no runs (SPEC rule 8)
  int64_t windowNs = 0;  // 0 = batches are not closed by time
};

[[noreturn]] void fail(const std::string& message) {
  throw std::runtime_error(message);
}

void check(const mcap::Status& status) {
  if (!status.ok()) {
    fail(status.message);
  }
}

template <typename T>
T parseNumber(std::string_view option, std::string_view text) {
  T value{};
  const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
  if (error != std::errc() || end != text.data() + text.size()) {
    fail("invalid value for " + std::string(option) + ": '" + std::string(text) + "'");
  }
  return value;
}

uint64_t parseSize(std::string_view option, std::string_view text, uint64_t min) {
  const auto size = parseNumber<uint64_t>(option, text);
  if (size < min || size > MaxSizeOption) {
    fail(std::string(option) + " must be " + std::to_string(min) + " to " + std::to_string(MaxSizeOption));
  }
  return size;
}

Options parseArgs(int argc, char** argv) {
  Options options;
  std::vector<std::string> paths;
  for (int i = 1; i < argc; ++i) {
    const std::string_view arg = argv[i];
    if (arg.substr(0, 2) != "--") {
      paths.emplace_back(arg);
      continue;
    }
    if (arg != "--batch-bytes" && arg != "--large-threshold" && arg != "--zstd-level" && arg != "--window-secs" &&
        arg != "--run-bytes") {
      fail("unknown option " + std::string(arg));
    }
    if (++i == argc) {
      fail(std::string(arg) + " needs a value");
    }
    if (arg == "--window-secs") {
      const double secs = parseNumber<double>(arg, argv[i]);
      const double ns = std::round(secs * 1e9);
      if (secs != 0 && !(secs >= 0.001 && ns < 9.2e18)) {  // also rejects NaN; a smaller window overflows its number
        fail("--window-secs is out of range: it must be 0, or from 0.001 to 9.2e9");
      }
      options.windowNs = int64_t(ns);
    } else if (arg == "--run-bytes") {
      options.runBytes = parseSize(arg, argv[i], 0);
    } else if (arg == "--large-threshold") {
      options.largeThreshold = parseSize(arg, argv[i], 1);
    } else if (arg == "--zstd-level") {
      options.zstdLevel = parseNumber<int>(arg, argv[i]);
      if (options.zstdLevel < -7 || options.zstdLevel > 19 || options.zstdLevel == 0) {
        fail("--zstd-level must be -7 to -1 or 1 to 19");
      }
    } else {
      options.batchBytes = parseSize(arg, argv[i], 1);
    }
  }
  if (paths.size() != 2) {
    fail("usage: mcap-repack <input.mcap> <output.mcap> [--batch-bytes N] [--large-threshold N] "
         "[--zstd-level N] [--window-secs F] [--run-bytes N (default 8388608, 0 = off)]");
  }
  options.input = paths[0];
  options.output = paths[1];
  return options;
}

// Stops when the output path cannot be a regular file. A symlink is permitted: the rename replaces it.
void checkOutputPath(const std::string& path) {
  const std::string name = fs::path(path).filename().string();
  if (name.empty() || name == "." || name == "..") {
    fail("the output path '" + path + "' has no file name");
  }
  struct stat status{};
  if (::lstat(path.c_str(), &status) == 0 && !S_ISREG(status.st_mode) && !S_ISLNK(status.st_mode)) {
    fail("the output " + path + " exists and is not a regular file");
  }
}

// The output file. It has a unique temporary name until commit(). Without a commit, the destructor removes it. While the
// process runs it holds a lock on the file. So a temporary file without a lock is from a run that was killed.
class OutputFile final : public mcap::IWritable {
public:
  OutputFile(const std::string& path, const std::string& input)
      : path_(path) {
    fs::path folder = fs::path(path).parent_path();
    if (folder.empty()) {
      folder = ".";
    }
    // Opened now: after the rename it would be too late to stop.
    folder_.fd = ::open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    require(folder_.fd >= 0, "cannot open the folder of the output file");
    removeStale(folder, input);

    const int fd = createLocked();
    lock_.fd = ::fcntl(fd, F_DUPFD_CLOEXEC, 0);  // keeps the lock after file_ is closed, until the rename is done
    // mkstemp gives the mode 0600. The output gets the mode of an ordinary new file.
    const mode_t mask = ::umask(0);
    ::umask(mask);
    ::fchmod(fd, 0666 & ~mask);
    file_ = ::fdopen(fd, "wb");
    if (!file_ || lock_.fd < 0) {
      file_ ? std::fclose(file_) : ::close(fd);
      ::unlink(temporary_.c_str());
      fail("cannot open the temporary file");
    }
  }
  OutputFile(const OutputFile&) = delete;
  OutputFile& operator=(const OutputFile&) = delete;
  ~OutputFile() override {
    if (file_) {
      std::fclose(file_);
    }
    if (!temporary_.empty()) {
      ::unlink(temporary_.c_str());
    }
  }

  void commit() {
    require(std::fflush(file_) == 0, "cannot flush the output file");
    require(::fsync(::fileno(file_)) == 0, "cannot sync the output file to the disk");
    require(std::fclose(std::exchange(file_, nullptr)) == 0, "cannot close the output file");
    require(std::rename(temporary_.c_str(), path_.c_str()) == 0, "cannot rename the temporary file to the output file");
    temporary_.clear();  // from here on nothing removes the output: the older one is gone already
    // EINVAL and ENOTSUP: the file system cannot sync a folder.
    require(::fsync(folder_.fd) == 0 || errno == EINVAL || errno == ENOTSUP,
            "the output is complete, but the folder could not be synced");
  }

  void end() override {}
  uint64_t size() const override {
    return size_;
  }

private:
  static void require(bool ok, const char* message) {
    if (!ok) {
      fail(std::string(message) + ": " + std::strerror(errno));
    }
  }
  void handleWrite(const std::byte* data, uint64_t size) override {
    require(std::fwrite(data, 1, size, file_) == size, "cannot write the output file");
    size_ += size;
  }

  // Creates the temporary file and locks it. Between the two steps another run can take the lock and remove the file as a
  // stale one. Then it is made again.
  int createLocked() {
    for (int attempt = 0; attempt < 100; ++attempt) {
      temporary_ = path_ + TemporarySuffix + "XXXXXX";
      const int fd = ::mkostemp(temporary_.data(), O_CLOEXEC);
      if (fd < 0) {
        fail("cannot create a temporary file " + path_ + TemporarySuffix + "XXXXXX: " + std::strerror(errno));
      }
      // Another error: the file system has no locks. Then no run can take the file for a stale one either.
      const bool lost = ::flock(fd, LOCK_EX | LOCK_NB) != 0 && errno == EWOULDBLOCK;
      struct stat status{};
      if (!lost && ::fstat(fd, &status) == 0 && status.st_nlink > 0) {
        return fd;
      }
      ::unlink(temporary_.c_str());
      ::close(fd);
    }
    fail("cannot lock a temporary file " + path_ + TemporarySuffix + "XXXXXX after 100 attempts");
  }

  // The prefix and exactly six of the characters that mkostemp makes.
  static bool isTemporaryName(const std::string& name, const std::string& prefix) {
    return name.size() == prefix.size() + 6 && name.compare(0, prefix.size(), prefix) == 0 &&
           name.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789", prefix.size()) ==
             std::string::npos;
  }

  // Removes the temporary files of killed runs with this output: the name of a temporary file, and no lock. Never removes
  // the input, or the file that an older output (a symlink) leads to, whatever the name is.
  void removeStale(const fs::path& folder, const std::string& input) const {
    const std::string prefix = fs::path(path_).filename().string() + TemporarySuffix;
    const auto same = [](const struct stat& a, const struct stat& b) {
      return a.st_dev == b.st_dev && a.st_ino == b.st_ino;
    };
    struct stat inputStatus{};
    require(::stat(input.c_str(), &inputStatus) == 0, "cannot read the input file");
    struct stat outputStatus{};
    const bool outputExists = ::stat(path_.c_str(), &outputStatus) == 0;
    std::error_code ignored;
    for (fs::directory_iterator it(folder, ignored), end; !ignored && it != end; it.increment(ignored)) {
      if (!isTemporaryName(it->path().filename().string(), prefix)) {
        continue;
      }
      const Descriptor file{::open(it->path().c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)};
      struct stat status{};
      if (file.fd < 0 || ::fstat(file.fd, &status) != 0 || !S_ISREG(status.st_mode) || same(status, inputStatus) ||
          (outputExists && same(status, outputStatus)) || ::flock(file.fd, LOCK_EX | LOCK_NB) != 0) {
        continue;
      }
      struct stat now{};  // the name can lead to another file since the open
      if (::lstat(it->path().c_str(), &now) == 0 && same(now, status)) {
        ::unlink(it->path().c_str());
      }
    }
  }

  struct Descriptor {
    int fd = -1;
    ~Descriptor() {
      if (fd >= 0) {
        ::close(fd);
      }
    }
  };

  static constexpr const char* TemporarySuffix = ".mcap-repack-tmp.";
  std::string path_;
  std::string temporary_;  // empty after the rename
  Descriptor folder_;
  Descriptor lock_;
  std::FILE* file_ = nullptr;
  uint64_t size_ = 0;
};

// The future content of one chunk: serialized Message records of one channel.
struct Batch {
  mcap::ChannelId channelId = 0;
  int64_t window = 0;
  uint64_t payloadBytes = 0;
  mcap::Timestamp start = mcap::MaxTime;
  mcap::Timestamp end = 0;
  mcap::BufferWriter records{0};
  mcap::MessageIndex index;

  Batch(mcap::ChannelId channel, int64_t windowIndex)
      : channelId(channel)
      , window(windowIndex)
      , index{channel, {}} {}

  void add(const mcap::Message& message) {
    addIndex(message);
    Writer::write(records, message);
  }

  void addIndex(const mcap::Message& message) {
    index.records.emplace_back(message.logTime, records.size());
    payloadBytes += message.dataSize;
    start = std::min(start, message.logTime);
    end = std::max(end, message.logTime);
  }
};

class Repacker {
public:
  Repacker(const Options& options, mcap::IWritable& output)
      : options_(options)
      , out_(output)
      , zstd_(ZSTD_createCCtx(), &ZSTD_freeCCtx)
      , run_(options.runBytes == 0 ? 0 : std::min(options.runBytes, MaxRunReserve) + RunSlack) {
    // zstd is called directly: mcap::ZStdWriter knows only the levels -5, -3, 1, 5 and 19.
    if (!zstd_ || ZSTD_isError(ZSTD_CCtx_setParameter(zstd_.get(), ZSTD_c_compressionLevel, options.zstdLevel))) {
      fail("cannot set up the zstd compressor");
    }
    chunk_.crcEnabled = true;
    out_.crcEnabled = true;
  }

  void run(mcap::IReadable& input) {
    checkMagic(input, 0);
    Writer::writeMagic(out_);
    updateInputCrc(reinterpret_cast<const std::byte*>(mcap::Magic), sizeof(mcap::Magic));
    mcap::RecordReader reader(input, sizeof(mcap::Magic));
    bool footer = false;
    // The summary is read too: libmcap records a channel without messages only there.
    while (!footer) {
      const uint64_t offset = reader.offset;
      const auto record = reader.next();
      if (!record) {
        fail("the input is not complete, it has no Footer record: " + reader.status().message + "." + RecoverHint);
      }
      if ((offset == sizeof(mcap::Magic)) != (record->opcode == mcap::OpCode::Header)) {
        fail("the input must have exactly one Header record, at the start; found " + describe(*record, offset));
      }
      checkSection(*record, offset);
      checkInputCrc(*record, offset);
      footer = record->opcode == mcap::OpCode::Footer;
      handleRecord(*record, offset);
    }
    checkMagic(input, reader.offset);
    const uint64_t end = reader.offset + sizeof(mcap::Magic);
    if (end != input.size()) {
      fail("the input has " + std::to_string(input.size() - end) + " bytes after its closing magic, from offset " +
           std::to_string(end));
    }
    for (const auto& statistics : inputStatistics_) {
      checkStatistics(statistics);
    }
    finish();
  }

  const mcap::Statistics& statistics() const {
    return stats_;
  }
  uint64_t largeChunks() const {
    return largeChunks_;
  }

private:
  static void checkMagic(mcap::IReadable& input, uint64_t offset) {
    std::byte* data = nullptr;
    if (input.read(&data, offset, sizeof(mcap::Magic)) != sizeof(mcap::Magic) ||
        std::memcmp(data, mcap::Magic, sizeof(mcap::Magic)) != 0) {
      fail("the input is not a complete MCAP file: no magic bytes at offset " + std::to_string(offset) + "." +
           (offset == 0 ? "" : RecoverHint));
    }
  }

  // `offset` is in the chunk when a chunk is open.
  std::string describe(const mcap::Record& record, uint64_t offset) const {
    return "a record with opcode 0x" + mcap::internal::ToHex(uint8_t(record.opcode)) + " (" +
           std::string(mcap::OpCodeString(record.opcode)) + ") at offset " + std::to_string(offset) +
           (openChunk_ ? " in the chunk at offset " + std::to_string(*openChunk_) : "");
  }

  void checkRead(const mcap::Status& status, const mcap::Record& record, uint64_t offset) const {
    if (!status.ok()) {
      fail("the input is damaged: cannot read " + describe(record, offset) + ": " + status.message + "." + RecoverHint);
    }
  }

  // `known` = the size of the fields that the tool knows. For each record that is not copied byte for byte.
  void checkSize(const mcap::Record& record, uint64_t offset, uint64_t known) const {
    if (record.dataSize != known) {
      fail("cannot carry over " + describe(record, offset) + ": it has unknown fields at its end");
    }
  }

  // Stops at a record that the tool does not know, or that is in the wrong section of the file.
  void checkSection(const mcap::Record& record, uint64_t offset) const {
    switch (record.opcode) {
      case mcap::OpCode::Header:
      case mcap::OpCode::Schema:
      case mcap::OpCode::Channel:
        break;
      case mcap::OpCode::Message:
      case mcap::OpCode::Chunk:
      case mcap::OpCode::MessageIndex:
      case mcap::OpCode::Attachment:
      case mcap::OpCode::Metadata:
      case mcap::OpCode::DataEnd:
        if (dataEnded_) {
          fail("the input is damaged: " + describe(record, offset) + " is after the DataEnd record");
        }
        break;
      case mcap::OpCode::ChunkIndex:
      case mcap::OpCode::AttachmentIndex:
      case mcap::OpCode::Statistics:
      case mcap::OpCode::MetadataIndex:
      case mcap::OpCode::SummaryOffset:
      case mcap::OpCode::Footer:
        if (!dataEnded_) {
          fail("the input is damaged: no DataEnd record before " + describe(record, offset));
        }
        break;
      default:
        fail("cannot carry over " + describe(record, offset) + ": the opcode is not known." +
             (uint8_t(record.opcode) == 0 ? RecoverHint : ""));  // zeros at the end: a file that was not closed
    }
  }

  void updateInputCrc(const std::byte* data, uint64_t size) {
    inputCrc_ = mcap::internal::crc32Update(inputCrc_, data, size);
  }

  // The CRC of the data section is of all bytes from the start of the file to the DataEnd record. The CRC of the summary
  // is of all bytes from the end of the DataEnd record to the CRC field of the footer. 0 = the input has no CRC.
  void checkInputCrc(const mcap::Record& record, uint64_t offset) {
    const auto verify = [this](uint32_t expected, const char* what) {
      if (expected != 0 && mcap::internal::crc32Final(inputCrc_) != expected) {
        fail(std::string("the input is damaged: the CRC of ") + what + " is wrong");
      }
    };
    if (record.opcode == mcap::OpCode::DataEnd) {
      mcap::DataEnd dataEnd{};
      checkRead(mcap::McapReader::ParseDataEnd(record, &dataEnd), record, offset);
      verify(dataEnd.dataSectionCrc, "the data section");
      inputCrc_ = mcap::internal::CRC32_INIT;
      return;
    }
    std::byte head[9];
    std::memcpy(head, &record.opcode, 1);
    std::memcpy(head + 1, &record.dataSize, 8);
    updateInputCrc(head, sizeof(head));
    if (record.opcode == mcap::OpCode::Footer) {
      mcap::Footer footer;
      checkRead(mcap::McapReader::ParseFooter(record, &footer), record, offset);
      updateInputCrc(record.data, 8 + 8);
      verify(footer.summaryCrc, "the summary");
    } else {
      updateInputCrc(record.data, record.dataSize);
    }
  }

  // Not the counts of schemas and channels: writers count them in different ways. rosbag2, for example, counts only those
  // that have a message.
  void checkStatistics(const mcap::Statistics& input) const {
    const auto compare = [](const std::string& what, uint64_t expected, uint64_t found) {
      if (expected != found) {
        fail("the input is damaged: its statistics give " + std::to_string(expected) + " " + what + ", but it has " +
             std::to_string(found));
      }
    };
    compare("messages", input.messageCount, stats_.messageCount);
    compare("attachments", input.attachmentCount, stats_.attachmentCount);
    compare("metadata records", input.metadataCount, stats_.metadataCount);
    compare("chunks", input.chunkCount, inputChunks_);
    if (input.channelMessageCounts.empty()) {
      return;  // not present
    }
    const auto countOf = [](const auto& counts, mcap::ChannelId id) {
      const auto it = counts.find(id);
      return it == counts.end() ? 0 : it->second;
    };
    for (const auto& entry : input.channelMessageCounts) {
      if (channels_.count(entry.first) == 0) {
        fail("the input is damaged: its statistics name the channel " + std::to_string(entry.first) +
             ", which the file does not define");
      }
    }
    for (const auto* counts : {&input.channelMessageCounts, &stats_.channelMessageCounts}) {
      for (const auto& entry : *counts) {
        compare("messages of channel " + std::to_string(entry.first), countOf(input.channelMessageCounts, entry.first),
                countOf(stats_.channelMessageCounts, entry.first));
      }
    }
  }

  void handleRecord(const mcap::Record& record, uint64_t offset) {
    if (record.opcode != mcap::OpCode::MessageIndex) {
      afterChunk_ = record.opcode == mcap::OpCode::Chunk;
      chunkChannels_.clear();
    }
    switch (record.opcode) {
      case mcap::OpCode::Header: {
        mcap::Header header;
        checkRead(mcap::McapReader::ParseHeader(record, &header), record, offset);
        checkSize(record, offset, 4 + header.profile.size() + 4 + header.library.size());
        header.library += header.library.empty() ? "" : "; ";
        header.library += "repacked by mcap-repack";
        Writer::write(out_, header);
        break;
      }
      case mcap::OpCode::Chunk:
        ++inputChunks_;
        handleChunk(record, offset);
        break;
      case mcap::OpCode::Schema:
      case mcap::OpCode::Channel:
      case mcap::OpCode::Message:
        handleChunkable(record, offset);
        break;
      case mcap::OpCode::Attachment:
        handleAttachment(record, offset);
        break;
      case mcap::OpCode::Metadata: {
        mcap::Metadata metadata;
        checkRead(mcap::McapReader::ParseMetadata(record, &metadata), record, offset);
        auto& index = metadataIndex_.emplace_back(metadata, out_.size());
        index.length = Writer::write(out_, record);
        ++stats_.metadataCount;
        break;
      }
      case mcap::OpCode::DataEnd:
        checkSize(record, offset, 4);
        dataEnded_ = true;
        break;
      case mcap::OpCode::Statistics: {
        auto& statistics = inputStatistics_.emplace_back();
        checkRead(mcap::McapReader::ParseStatistics(record, &statistics), record, offset);
        const uint32_t countsSize = mcap::internal::ParseUint32(record.data + 42);
        checkSize(record, offset, 46 + uint64_t(countsSize));
        if (statistics.channelMessageCounts.size() != countsSize / 10) {
          fail("the input is damaged: its statistics name a channel twice, " + describe(record, offset));
        }
        break;
      }
      case mcap::OpCode::Footer:
        break;  // checkInputCrc has parsed it; ParseFooter accepts only the exact size
      default:
        checkIndex(record, offset);
        break;
    }
  }

  // The indexes are made again for the output. They are parsed all the same: a damaged opcode can make another record,
  // a chunk for example, look like an index.
  void checkIndex(const mcap::Record& record, uint64_t offset) {
    switch (record.opcode) {
      case mcap::OpCode::MessageIndex: {
        mcap::MessageIndex index;
        checkRead(mcap::McapReader::ParseMessageIndex(record, &index), record, offset);
        checkSize(record, offset, 6 + 16 * index.records.size());
        // One index for each channel of the chunk before it. Some writers can add empty ones.
        if (!afterChunk_ || (!index.records.empty() && chunkChannels_.erase(index.channelId) == 0)) {
          fail("the input is damaged: " + describe(record, offset) + " does not belong to the chunk before it");
        }
        break;
      }
      case mcap::OpCode::ChunkIndex: {
        mcap::ChunkIndex index;
        checkRead(mcap::McapReader::ParseChunkIndex(record, &index), record, offset);
        const uint64_t offsetsSize = mcap::internal::ParseUint32(record.data + 32);
        checkSize(record, offset, 36 + offsetsSize + 8 + 4 + index.compression.size() + 8 + 8);
        break;
      }
      case mcap::OpCode::AttachmentIndex: {
        mcap::AttachmentIndex index;
        checkRead(mcap::McapReader::ParseAttachmentIndex(record, &index), record, offset);
        checkSize(record, offset, 40 + 4 + index.name.size() + 4 + index.mediaType.size());
        break;
      }
      case mcap::OpCode::MetadataIndex: {
        mcap::MetadataIndex index;
        checkRead(mcap::McapReader::ParseMetadataIndex(record, &index), record, offset);
        checkSize(record, offset, 16 + 4 + index.name.size());
        break;
      }
      case mcap::OpCode::SummaryOffset: {
        mcap::SummaryOffset summaryOffset;
        checkRead(mcap::McapReader::ParseSummaryOffset(record, &summaryOffset), record, offset);
        checkSize(record, offset, 17);
        break;
      }
      default:
        fail("no rule for " + describe(record, offset));
    }
  }

  void handleAttachment(const mcap::Record& record, uint64_t offset) {
    mcap::Attachment attachment;
    checkRead(mcap::McapReader::ParseAttachment(record, &attachment), record, offset);
    // ParseAttachment computes the position of the CRC with 32 bits, which is wrong from 4 GiB on.
    const uint64_t crcOffset = uint64_t(attachment.data - record.data) + attachment.dataSize;
    if (crcOffset + 4 > record.dataSize) {
      fail("the input is damaged: no CRC field in " + describe(record, offset));
    }
    const uint32_t expected = mcap::internal::ParseUint32(record.data + crcOffset);
    const uint32_t crc = mcap::internal::crc32Update(mcap::internal::CRC32_INIT, record.data, crcOffset);
    if (expected != 0 && mcap::internal::crc32Final(crc) != expected) {
      fail("the input is damaged: the CRC of the attachment '" + attachment.name + "' is wrong, " +
           describe(record, offset));
    }
    auto& index = attachmentIndex_.emplace_back(attachment, out_.size());
    index.length = Writer::write(out_, record);
    ++stats_.attachmentCount;
  }

  void handleChunk(const mcap::Record& record, uint64_t offset) {
    mcap::Chunk chunk;
    checkRead(mcap::McapReader::ParseChunk(record, &chunk), record, offset);
    checkSize(record, offset, uint64_t(chunk.records - record.data) + chunk.compressedSize);
    const auto compression = mcap::McapReader::ParseCompression(chunk.compression);
    if (!compression) {
      fail("unknown chunk compression '" + chunk.compression + "' in " + describe(record, offset));
    }
    mcap::ICompressedReader* reader = &plainReader_;
    if (*compression == mcap::Compression::Zstd) {
      reader = &zstdReader_;
    } else if (*compression == mcap::Compression::Lz4) {
      reader = &lz4Reader_;
    }
    reader->reset(chunk.records, chunk.compressedSize, chunk.uncompressedSize);
    checkRead(reader->status(), record, offset);

    // The library does not verify this CRC. Without the test, damaged data would get a new, valid CRC.
    if (chunk.uncompressedCrc != 0) {
      std::byte* data = nullptr;
      const uint64_t size = reader->read(&data, 0, reader->size());
      const uint32_t crc = mcap::internal::crc32Update(mcap::internal::CRC32_INIT, data, size);
      if (mcap::internal::crc32Final(crc) != chunk.uncompressedCrc) {
        fail("the input is damaged: CRC mismatch in " + describe(record, offset));
      }
    }

    openChunk_ = offset;
    mcap::RecordReader records(*reader, 0, reader->size());
    while (const auto inner = records.next()) {
      if (inner->opcode != mcap::OpCode::Schema && inner->opcode != mcap::OpCode::Channel &&
          inner->opcode != mcap::OpCode::Message) {
        fail("cannot carry over " + describe(*inner, records.curRecordOffset()) +
             ": only schemas, channels and messages can be in a chunk");
      }
      handleChunkable(*inner, records.curRecordOffset());
    }
    openChunk_.reset();
    checkRead(records.status(), record, offset);
  }

  void handleChunkable(const mcap::Record& record, uint64_t offset) {
    if (record.opcode == mcap::OpCode::Message) {
      mcap::Message message;
      checkRead(mcap::McapReader::ParseMessage(record, &message), record, offset);
      if (openChunk_) {
        chunkChannels_.insert(message.channelId);
      }
      handleMessage(message);
    } else if (record.opcode == mcap::OpCode::Schema) {
      mcap::Schema schema;
      checkRead(mcap::McapReader::ParseSchema(record, &schema), record, offset);
      if (schema.id == 0) {
        fail("the input is not valid: a Schema record has the id 0");
      }
      const auto [it, added] = schemas_.try_emplace(schema.id);
      if (added) {
        it->second.bytes.assign(record.data, record.data + record.dataSize);
      } else if (!sameBytes(it->second.bytes, record)) {  // a schema has no field that can be written in two ways
        fail("schema id " + std::to_string(schema.id) + " has two different definitions");
      }
    } else if (record.opcode == mcap::OpCode::Channel) {
      mcap::Channel channel;
      checkRead(mcap::McapReader::ParseChannel(record, &channel), record, offset);
      const auto [it, added] = channels_.try_emplace(channel.id);
      if (added) {
        it->second = {{record.data, record.data + record.dataSize}, channel.schemaId, channel.topic};
      } else if (!sameBytes(it->second.bytes, record) && !sameChannel(it->second.bytes, record)) {
        fail("channel id " + std::to_string(channel.id) + " has two different definitions");
      }
    }
  }

  static bool sameBytes(const mcap::ByteArray& known, const mcap::Record& record) {
    return known.size() == record.dataSize && std::memcmp(known.data(), record.data, known.size()) == 0;
  }

  // The fields before the metadata, the pairs, and what is after the metadata. ParseChannel cannot be used: its map drops
  // a key that is there twice.
  static auto channelMeaning(const mcap::Record& record) {
    const auto text = [&record](uint64_t offset) {
      std::string_view value;
      check(mcap::internal::ParseStringView(record.data + offset, record.dataSize - offset, &value));
      return value;
    };
    uint64_t offset = 2 + 2;
    offset += 4 + text(offset).size();  // topic
    offset += 4 + text(offset).size();  // message encoding
    const std::string_view fields(reinterpret_cast<const char*>(record.data), offset);
    const uint64_t end = offset + 4 + text(offset).size();
    offset += 4;
    std::map<std::string_view, std::vector<std::string_view>> pairs;  // the values of one key keep their order
    while (offset < end) {
      const auto key = text(offset);
      offset += 4 + key.size();
      const auto value = text(offset);
      offset += 4 + value.size();
      pairs[key].push_back(value);
    }
    const std::string_view rest(reinterpret_cast<const char*>(record.data) + end, record.dataSize - end);
    return std::make_tuple(fields, std::move(pairs), rest);
  }

  // Two valid channel records of one id: the same meaning is the same fields and the same metadata pairs. The keys can be in
  // any order, the values of a key that is there twice cannot. The Go tools write the copy in the summary with sorted keys.
  static bool sameChannel(mcap::ByteArray& known, const mcap::Record& record) {
    const mcap::Record knownRecord{record.opcode, known.size(), known.data()};
    return channelMeaning(knownRecord) == channelMeaning(record);
  }

  void handleMessage(const mcap::Message& message) {
    if (stats_.channelMessageCounts.count(message.channelId) == 0) {  // the first message of its channel
      const auto channel = channels_.find(message.channelId);
      if (channel == channels_.end()) {
        fail("a message refers to the unknown channel id " + std::to_string(message.channelId));
      }
      if (channel->second.schemaId != 0) {
        findSchema(channel->second);
      }
    }
    if (stats_.messageCount == 0) {
      firstLogTime_ = message.logTime;
      stats_.messageStartTime = message.logTime;
    }
    ++stats_.messageCount;
    ++stats_.channelMessageCounts[message.channelId];
    payloadBytes_[message.channelId] += message.dataSize;
    stats_.messageStartTime = std::min(stats_.messageStartTime, message.logTime);
    stats_.messageEndTime = std::max(stats_.messageEndTime, message.logTime);

    const int64_t window = windowIndex(message.logTime);
    const bool large = message.dataSize >= options_.largeThreshold;
    if (window > newestWindow_) {  // SPEC rule 5
      newestWindow_ = window;
      closeAll();
    }
    auto open = openByChannel_.find(message.channelId);
    if (open != openByChannel_.end() && (large || open->second->window != window)) {
      close(open->second);
      open = openByChannel_.end();
    }
    if (large) {
      Batch single(message.channelId, window);
      single.addIndex(message);
      if (runChannels_.count(message.channelId) != 0) {
        writeRun();  // keeps the order of the messages of this channel
      }
      writeChunk(single, out_, &message);
      ++largeChunks_;
      return;
    }
    if (open == openByChannel_.end()) {
      const auto batch = open_.emplace(open_.end(), message.channelId, window);
      open = openByChannel_.emplace(message.channelId, batch).first;
    }
    open->second->add(message);
    if (open->second->payloadBytes >= options_.batchBytes ||
        open->second->index.records.size() >= MaxBatchMessages) {
      close(open->second);
    }
  }

  // floor((logTime - T0) / window). A message can be older than the first one. Without --window-secs, all messages are
  // in window 0, so no batch is closed by time.
  int64_t windowIndex(mcap::Timestamp logTime) const {
    if (options_.windowNs == 0) {
      return 0;
    }
    const __int128 delta = __int128(logTime) - __int128(firstLogTime_);
    const __int128 quotient = delta / options_.windowNs;
    return int64_t(delta % options_.windowNs < 0 ? quotient - 1 : quotient);
  }

  void close(std::list<Batch>::iterator batch) {
    if (options_.runBytes == 0) {
      writeChunk(*batch, out_);
    } else {
      writeChunk(*batch, run_);
      runChannels_.insert(batch->channelId);
    }
    openByChannel_.erase(batch->channelId);
    open_.erase(batch);
    if (options_.runBytes != 0 && run_.size() >= options_.runBytes) {
      writeRun();
    }
  }

  void closeAll() {
    while (!open_.empty()) {
      close(open_.begin());
    }
  }

  // Writes the pending run to the file, the channels with the smallest messages first. The sort is stable, so the chunks
  // of one channel keep their order. Until now the chunk indexes have offsets relative to the start of the run.
  void writeRun() {
    const auto sortKey = [this](const mcap::ChunkIndex& index) {
      const mcap::ChannelId channelId = index.messageIndexOffsets.begin()->first;
      const double mean = double(payloadBytes_.at(channelId)) / double(stats_.channelMessageCounts.at(channelId));
      return std::make_pair(mean, channelId);
    };
    std::stable_sort(runIndex_.begin(), runIndex_.end(),
                     [&](const auto& a, const auto& b) { return sortKey(a) < sortKey(b); });
    for (auto& index : runIndex_) {
      const uint64_t runOffset = index.chunkStartOffset;
      index.chunkStartOffset = out_.size();
      for (auto& [channelId, offset] : index.messageIndexOffsets) {
        offset = offset - runOffset + out_.size();
      }
      out_.write(run_.data() + runOffset, index.chunkLength + index.messageIndexLength);
      chunkIndex_.push_back(std::move(index));
    }
    run_.clear();
    runIndex_.clear();
    runChannels_.clear();
    writtenSchemas_.merge(runSchemas_);
    runSchemas_.clear();
  }

  // The definitions are written from the bytes of the input record.
  static void writeBytes(mcap::IWritable& output, mcap::OpCode opcode, mcap::ByteArray& bytes) {
    Writer::write(output, mcap::Record{opcode, bytes.size(), bytes.data()});
  }

  // Writes the channel, and its schema, if the file does not have them yet. The chunks of the pending run change places
  // later, so a schema in the run does not count: each channel that needs it gets its own copy.
  void writeDefinitions(mcap::IWritable& output, mcap::ChannelId id, bool toRun) {
    if (!writtenChannels_.insert(id).second) {
      return;
    }
    auto& channel = channels_.at(id);
    if (channel.schemaId != 0) {
      auto& schema = findSchema(channel);
      if (writtenSchemas_.count(channel.schemaId) == 0) {
        writeBytes(output, mcap::OpCode::Schema, schema.bytes);
        (toRun ? runSchemas_ : writtenSchemas_).insert(channel.schemaId);
      }
    }
    writeBytes(output, mcap::OpCode::Channel, channel.bytes);
  }

  // Writes a chunk and its message index to the file or to the pending run. A large message is not in batch.records: it
  // goes from the input to the chunk without that copy.
  void writeChunk(Batch& batch, mcap::IWritable& output, const mcap::Message* large = nullptr) {
    const bool toRun = &output == &run_;
    chunk_.clear();
    writeDefinitions(chunk_, batch.channelId, toRun);
    const uint64_t recordBytes = large ? 9 + Writer::getRecordSize(*large) : batch.records.size();
    if (chunk_.size() + recordBytes > MaxChunkBytes) {
      fail("a chunk of channel " + std::to_string(batch.channelId) + " would have " +
           std::to_string(chunk_.size() + recordBytes) + " bytes; the readers cannot open a chunk above 2 GiB");
    }
    for (auto& entry : batch.index.records) {
      entry.second += chunk_.size();
    }
    if (large) {
      Writer::write(chunk_, *large);
    } else {
      chunk_.write(batch.records.data(), batch.records.size());
    }

    // The same two tests, with the same constants, as McapWriter::writeChunk (SPEC rule 6).
    const uint64_t size = chunk_.size();
    size_t compressedSize = 0;
    bool compress = size >= 1024;
    if (compress) {
      compressed_.resize(ZSTD_compressBound(size));
      compressedSize = ZSTD_compress2(zstd_.get(), compressed_.data(), compressed_.size(), chunk_.data(), size);
      if (ZSTD_isError(compressedSize)) {
        fail(std::string("zstd compression failed: ") + ZSTD_getErrorName(compressedSize));
      }
      compress = double(size) / double(compressedSize) >= 1.02;
    }

    mcap::ChunkIndex index{};
    index.messageStartTime = batch.start;
    index.messageEndTime = batch.end;
    index.chunkStartOffset = output.size();
    index.compression = compress ? "zstd" : "";
    index.compressedSize = compress ? compressedSize : size;
    index.uncompressedSize = size;
    index.chunkLength = Writer::write(
      output, mcap::Chunk{batch.start, batch.end, index.uncompressedSize, chunk_.crc(), index.compression,
                        index.compressedSize, compress ? compressed_.data() : chunk_.data()});
    index.messageIndexOffsets.emplace(batch.channelId, output.size());
    index.messageIndexLength = Writer::write(output, batch.index);
    (toRun ? runIndex_ : chunkIndex_).push_back(std::move(index));
    ++stats_.chunkCount;
  }

  // Writes one group of summary records and remembers its Summary Offset record.
  template <typename Records, typename Write>
  void writeGroup(mcap::OpCode opcode, Records&& records, Write write) {
    const uint64_t start = out_.size();
    for (auto& record : records) {
      write(record);
    }
    if (out_.size() != start) {
      summaryOffsets_.push_back({opcode, start, out_.size() - start});
    }
  }

  void finish() {
    closeAll();
    writeRun();
    // Channels without messages, and schemas without channels, are in no chunk.
    for (const auto& entry : channels_) {
      writeDefinitions(out_, entry.first, false);
    }
    for (auto& [id, schema] : schemas_) {
      if (writtenSchemas_.insert(id).second) {
        writeBytes(out_, mcap::OpCode::Schema, schema.bytes);
      }
    }
    Writer::write(out_, mcap::DataEnd{out_.crc()});

    out_.resetCrc();
    stats_.schemaCount = uint16_t(schemas_.size());
    stats_.channelCount = uint32_t(channels_.size());
    const auto definition = [this](mcap::OpCode opcode) {
      return [this, opcode](auto& entry) { writeBytes(out_, opcode, entry.second.bytes); };
    };
    const auto self = [this](const auto& record) { Writer::write(out_, record); };
    const uint64_t summaryStart = out_.size();
    writeGroup(mcap::OpCode::Schema, schemas_, definition(mcap::OpCode::Schema));
    writeGroup(mcap::OpCode::Channel, channels_, definition(mcap::OpCode::Channel));
    writeGroup(mcap::OpCode::Statistics, std::initializer_list<mcap::Statistics>{stats_}, self);
    writeGroup(mcap::OpCode::ChunkIndex, chunkIndex_, self);
    writeGroup(mcap::OpCode::AttachmentIndex, attachmentIndex_, self);
    writeGroup(mcap::OpCode::MetadataIndex, metadataIndex_, self);
    const uint64_t summaryOffsetStart = out_.size();
    for (const auto& offset : summaryOffsets_) {
      Writer::write(out_, offset);
    }
    Writer::write(out_, mcap::Footer{summaryStart, summaryOffsetStart}, true);
    Writer::writeMagic(out_);
  }

  struct SchemaRecord {
    mcap::ByteArray bytes;  // the content of the input record
  };
  struct ChannelRecord {
    mcap::ByteArray bytes;
    mcap::SchemaId schemaId;
    std::string topic;
  };

  SchemaRecord& findSchema(const ChannelRecord& channel) {
    const auto schema = schemas_.find(channel.schemaId);
    if (schema == schemas_.end()) {
      fail("the input is not valid: the channel '" + channel.topic + "' refers to the unknown schema id " +
           std::to_string(channel.schemaId) +
           ". `mcap recover <file> -o <fixed>` makes a file that can be converted, but drops a channel with no messages");
    }
    return schema->second;
  }

  const Options& options_;
  mcap::IWritable& out_;
  std::unique_ptr<ZSTD_CCtx, size_t (*)(ZSTD_CCtx*)> zstd_;
  mcap::BufferWriter chunk_{0};  // the uncompressed records of the chunk that is being written
  mcap::ByteArray compressed_;
  mcap::BufferReader plainReader_;
  mcap::ZStdReader zstdReader_;
  mcap::LZ4Reader lz4Reader_;

  std::map<mcap::SchemaId, SchemaRecord> schemas_;
  std::map<mcap::ChannelId, ChannelRecord> channels_;
  std::set<mcap::SchemaId> writtenSchemas_;
  std::set<mcap::ChannelId> writtenChannels_;

  std::list<Batch> open_;  // in the order in which they were opened
  std::unordered_map<mcap::ChannelId, std::list<Batch>::iterator> openByChannel_;
  mcap::Timestamp firstLogTime_ = 0;
  int64_t newestWindow_ = 0;  // the first message is in window 0 by definition

  uint32_t inputCrc_ = mcap::internal::CRC32_INIT;  // of the current section of the input
  bool dataEnded_ = false;                          // the DataEnd record of the input was read
  uint32_t inputChunks_ = 0;
  std::optional<uint64_t> openChunk_;        // the offset of the input chunk whose records are read now
  bool afterChunk_ = false;                  // only MessageIndex records were read since the last input chunk
  std::set<mcap::ChannelId> chunkChannels_;  // of that chunk: channels with messages and without a MessageIndex yet
  std::vector<mcap::Statistics> inputStatistics_;

  mcap::Statistics stats_{};  // of the output
  std::unordered_map<mcap::ChannelId, uint64_t> payloadBytes_;  // of all messages read so far
  uint64_t largeChunks_ = 0;

  // The pending run (--run-bytes): finished chunks of small messages that are not in the file yet.
  static constexpr uint64_t MaxRunReserve = 64 << 20;
  static constexpr uint64_t RunSlack = 1 << 20;  // the last chunk goes over the limit; this avoids a reallocation
  mcap::BufferWriter run_;
  std::vector<mcap::ChunkIndex> runIndex_;
  std::set<mcap::ChannelId> runChannels_;
  std::set<mcap::SchemaId> runSchemas_;  // schemas that are in the run and not in the file

  std::vector<mcap::ChunkIndex> chunkIndex_;
  std::vector<mcap::AttachmentIndex> attachmentIndex_;
  std::vector<mcap::MetadataIndex> metadataIndex_;
  std::vector<mcap::SummaryOffset> summaryOffsets_;
};

void convert(const Options& options) {
  checkOutputPath(options.output);
  const std::unique_ptr<std::FILE, int (*)(std::FILE*)> inputFile(std::fopen(options.input.c_str(), "rb"),
                                                                  &std::fclose);
  if (!inputFile) {
    fail("cannot open the input file " + options.input);
  }
  std::error_code ignored;
  if (fs::equivalent(options.input, options.output, ignored)) {
    fail("the input and the output are the same file");
  }
  mcap::FileReader input(inputFile.get());

  OutputFile output(options.output, options.input);
  Repacker repacker(options, output);
  repacker.run(input);
  output.commit();

  const auto& stats = repacker.statistics();
  std::printf("{\"messages\":%llu,\"chunks\":%llu,\"large_chunks\":%llu,\"input_bytes\":%llu,\"output_bytes\":%llu}\n",
              (unsigned long long)stats.messageCount, (unsigned long long)stats.chunkCount,
              (unsigned long long)repacker.largeChunks(), (unsigned long long)input.size(),
              (unsigned long long)output.size());
}

}  // namespace

int main(int argc, char** argv) {
  try {
    convert(parseArgs(argc, argv));
    return 0;
  } catch (const std::exception& error) {
    std::fprintf(stderr, "mcap-repack: %s\n", error.what());
    return 1;
  }
}
