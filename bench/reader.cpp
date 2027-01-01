// Reads an MCAP file in one mode and prints one JSON line. Compiled twice: against the upstream MCAP headers and,
// with -DMCAP_FORK, against the fork in third_party/mcap_fork.
#define MCAP_IMPLEMENTATION
#include <mcap/reader.hpp>
#ifdef MCAP_FORK
#  include <mcap/parallel_reader.hpp>
#endif

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <map>
#include <string>
#include <thread>
#include <unordered_set>

namespace {

constexpr const char* kUsage =
  "usage: reader <file> full | full-fileorder | topic <name> | window <start_fraction> <seconds>\n"
  "       reader <file> small-topics <name>... | small-topics-fileorder <name>...\n"
  "       reader <file> stats <large_threshold>          messages and bytes of each topic\n"
#ifdef MCAP_FORK
  "       reader <file> parallel-full | parallel-topic <name>\n"
#endif
  ;

[[noreturn]] void fail(const std::string& msg) {
  std::cerr << "reader: " << msg << "\n";
  std::exit(1);
}

std::string jsonString(std::string_view s) {
  std::string out = "\"";
  for (const char c : s) {
    if (c == '"' || c == '\\') {
      (out += '\\') += c;
    } else if (static_cast<unsigned char>(c) < 0x20) {
      char buf[8];
      std::snprintf(buf, sizeof(buf), "\\u%04x", c);
      out += buf;
    } else {
      out += c;
    }
  }
  return out + '"';
}

// VmHWM and not getrusage: ru_maxrss keeps the peak of the process that called exec (the Python harness).
long peakRssKb() {
  std::ifstream status("/proc/self/status");
  for (std::string line; std::getline(status, line);) {
    if (line.rfind("VmHWM:", 0) == 0) {
      return std::strtol(line.c_str() + 6, nullptr, 10);
    }
  }
  return 0;
}

struct Totals {
  uint64_t messages = 0;
  uint64_t bytes = 0;
  uint64_t touched = 0;  // printed, so that the compiler keeps the reads

  void add(const mcap::Message& m) {
    ++messages;
    bytes += m.dataSize;
    for (uint64_t i = 0; i < m.dataSize; i += 4096) {
      touched += static_cast<uint8_t>(m.data[i]);
    }
  }
};

// Reads some topics in file order. readMessages(FileOrder) with a topic filter decompresses every chunk and drops the
// other messages after that. This function uses the chunk index to skip the chunks that hold none of the topics, as a
// converter of the small topics would do. Neighbouring chunks are read in one go.
void readTopicsInFileOrder(mcap::McapReader& reader, const std::unordered_set<std::string>& topics, Totals& totals,
                           const mcap::ProblemCallback& onProblem) {
  std::unordered_set<mcap::ChannelId> wanted;
  for (const auto& [id, channel] : reader.channels()) {
    if (topics.count(channel->topic)) {
      wanted.insert(id);
    }
  }
  auto chunks = reader.chunkIndexes();
  if (chunks.empty()) {
    fail("the file has no chunk index");
  }
  std::sort(chunks.begin(), chunks.end(),
            [](const auto& a, const auto& b) { return a.chunkStartOffset < b.chunkStartOffset; });
  const auto isWanted = [&](const mcap::ChunkIndex& c) {
    // Without message indexes the channels of a chunk are not known.
    return c.messageIndexOffsets.empty() ||
           std::any_of(c.messageIndexOffsets.begin(), c.messageIndexOffsets.end(),
                       [&](const auto& entry) { return wanted.count(entry.first) > 0; });
  };
  for (size_t i = 0; i < chunks.size(); ++i) {
    if (!isWanted(chunks[i])) {
      continue;
    }
    const auto start = chunks[i].chunkStartOffset;
    while (i + 1 < chunks.size() && isWanted(chunks[i + 1])) {
      ++i;
    }
    mcap::TypedRecordReader records(*reader.dataSource(), start, chunks[i].chunkStartOffset + chunks[i].chunkLength);
    records.onMessage = [&](const mcap::Message& m, mcap::ByteOffset, std::optional<mcap::ByteOffset>) {
      if (wanted.count(m.channelId)) {
        totals.add(m);
      }
    };
    while (records.next()) {
      if (!records.status().ok()) {
        onProblem(records.status());
      }
    }
    if (!records.status().ok()) {
      onProblem(records.status());
    }
  }
}

double number(const char* text) {
  char* end = nullptr;
  const double v = std::strtod(text, &end);
  if (end == text || *end != '\0' || !(v >= 0)) {
    fail(std::string("not a number >= 0: ") + text);
  }
  return v;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 3) {
    std::cerr << kUsage;
    return 2;
  }
  const std::string path = argv[1];
  const std::string mode = argv[2];
  std::string kind = mode;
  bool parallel = false;
#ifdef MCAP_FORK
  if (kind.rfind("parallel-", 0) == 0) {
    parallel = true;
    kind = kind.substr(9);
  }
#endif
  const int extra = argc - 3;
  if (!((kind == "full" && extra == 0) || (kind == "full-fileorder" && !parallel && extra == 0) ||
        (kind == "topic" && extra == 1) || (kind == "window" && !parallel && extra == 2) ||
        ((kind == "small-topics" || kind == "small-topics-fileorder") && !parallel && extra > 0) ||
        (kind == "stats" && !parallel && extra == 1))) {
    std::cerr << kUsage;
    return 2;
  }

  uint64_t problems = 0;
  std::string firstProblem;
  const auto onProblem = [&](const mcap::Status& s) {
    if (problems++ == 0) {
      firstProblem = s.message;
    }
  };

  const auto begin = std::chrono::steady_clock::now();

  // The fork is opened with ParallelReader::open(path), which uses a pread source and reads the summary
  // with AllowFallbackScan. Its serial modes use the McapReader inside it.
#ifdef MCAP_FORK
  mcap::ParallelReader parallelReader;
  if (const auto st = parallelReader.open(path); !st.ok()) {
    fail("cannot open: " + st.message);
  }
  mcap::McapReader& reader = parallelReader.reader();
#else
  mcap::McapReader reader;
  if (const auto st = reader.open(path); !st.ok()) {
    fail("cannot open: " + st.message);
  }
  if (const auto st = reader.readSummary(mcap::ReadSummaryMethod::AllowFallbackScan); !st.ok()) {
    fail("cannot read the summary: " + st.message);
  }
#endif

  mcap::ReadMessageOptions options;
  options.readOrder = (kind == "full-fileorder" || kind == "stats")
                        ? mcap::ReadMessageOptions::ReadOrder::FileOrder
                        : mcap::ReadMessageOptions::ReadOrder::LogTimeOrder;
  std::unordered_set<std::string> topics;
  if (kind == "small-topics" || kind == "small-topics-fileorder") {
    topics.insert(argv + 3, argv + argc);
    options.topicFilter = [&topics](std::string_view t) { return topics.count(std::string(t)) > 0; };
  } else if (kind == "topic") {
    options.topicFilter = [topic = std::string(argv[3])](std::string_view t) { return t == topic; };
  } else if (kind == "window") {
    const auto stats = reader.statistics();
    if (!stats) {
      fail("the file has no statistics, so a time window cannot be placed");
    }
    const double duration = double(stats->messageEndTime - stats->messageStartTime);
    options.startTime = stats->messageStartTime + mcap::Timestamp(duration * number(argv[3]));
    options.endTime = options.startTime + mcap::Timestamp(number(argv[4]) * 1e9);
  }

  Totals totals;
  if (kind == "stats") {
    struct TopicStats {
      uint64_t messages = 0, bytes = 0, large = 0;
    };
    const auto threshold = uint64_t(number(argv[3]));
    std::map<std::string, TopicStats> byTopic;
    auto view = reader.readMessages(onProblem, options);
    for (const auto& mv : view) {
      totals.add(mv.message);
      auto& t = byTopic[mv.channel->topic];
      ++t.messages;
      t.bytes += mv.message.dataSize;
      t.large += mv.message.dataSize >= threshold;
    }
    if (problems) {
      fail(std::to_string(problems) + " problem(s), first: " + firstProblem);
    }
    std::cout << "{\"mode\":\"stats\",\"messages\":" << totals.messages << ",\"payload_bytes\":" << totals.bytes
              << ",\"chunks\":" << reader.chunkIndexes().size() << ",\"channels\":" << reader.channels().size()
              << ",\"topics\":[";
    const char* sep = "";
    for (const auto& [name, t] : byTopic) {
      std::cout << sep << "{\"topic\":" << jsonString(name) << ",\"messages\":" << t.messages
                << ",\"bytes\":" << t.bytes << ",\"large\":" << t.large << "}";
      sep = ",";
    }
    std::cout << "]}\n";
    return 0;
  }

  if (kind == "small-topics-fileorder") {
    readTopicsInFileOrder(reader, topics, totals, onProblem);
  } else if (parallel) {
#ifdef MCAP_FORK
    // Typical options of a desktop application.
    mcap::ParallelReadOptions po;
    po.read = options;
    po.maxBytesInFlight = 256ULL * 1024 * 1024;
    po.threadCount = std::min(8u, std::max(2u, std::thread::hardware_concurrency()));
    auto view = parallelReader.readMessages(onProblem, po);
    for (auto it = view.begin(); it != view.end(); ++it) {
      totals.add(it->message);
    }
    if (const auto st = view.status(); !st.ok()) {
      fail("read failed: " + st.message);
    }
#endif
  } else {
    auto view = reader.readMessages(onProblem, options);
    for (const auto& mv : view) {
      totals.add(mv.message);
    }
  }
  const std::chrono::duration<double> wall = std::chrono::steady_clock::now() - begin;
  if (problems) {
    fail(std::to_string(problems) + " problem(s), first: " + firstProblem);
  }
  std::cout << "{\"mode\":" << jsonString(mode) << ",\"messages\":" << totals.messages
            << ",\"payload_bytes\":" << totals.bytes << ",\"wall_s\":" << wall.count()
            << ",\"peak_rss_kb\":" << peakRssKb() << ",\"touched\":" << totals.touched << "}\n";
  return 0;
}
