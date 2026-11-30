// Tests the production small batch and its low-memory and malformed ZIP fallbacks.
#include <CancellationCheck.h>

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

template <typename... Args>
void testLog(Args&&...) {}
#define LOG_ERR(...) testLog(__VA_ARGS__)
unsigned failAllocation = 0;
unsigned allocations = 0;
template <typename T>
std::unique_ptr<T> makeUniqueNoThrow() {
  return ++allocations == failAllocation ? nullptr : std::make_unique<T>();
}
template <typename T>
std::unique_ptr<T> makeUniqueNoThrow(size_t count) {
  return ++allocations == failAllocation ? nullptr : std::make_unique<T>(count);
}
namespace MemoryBudget {
constexpr size_t EPUB_INFLATE_INTERNAL_RESERVE = 16 * 1024;
size_t free = 32768;
size_t largest = 24000;
bool canAllocateInternal(const size_t bytes, const size_t reserve) {
  return bytes <= largest && bytes + reserve <= free;
}
}  // namespace MemoryBudget

struct Input {
  std::vector<std::string> items;
  size_t index = 0;
  bool seek(size_t position) {
    index = position;
    return position <= items.size();
  }
  size_t position() const { return index; }
};
struct Entry {
  std::string href;
};
Entry readSpineEntryFrom(Input& input) { return {input.items.at(input.index++)}; }
using SpineEntry = Entry;
namespace BookMetadataCache {
using SpineEntry = Entry;
}
namespace serialization {
using BufferedFileReader = Input;
}
bool readSpineEntryChecked(Input& input, SpineEntry& entry, size_t fileSize) {
  if (input.position() >= fileSize) return false;
  entry = readSpineEntryFrom(input);
  return true;
}
namespace FsHelpers {
std::string normalisePath(const std::string& path) { return path; }
}  // namespace FsHelpers

struct ZipFile {
  struct EntryTarget {
    uint64_t hash;
    uint16_t len;
    uint16_t index;
    const char* path;
  };
  struct EntryIdentity {
    uint32_t crc32 = 0;
    uint32_t compressedSize = 0;
    uint32_t uncompressedSize = 0;
    bool found = false;
  };
  std::vector<std::string> queries;
  unsigned calls = 0;
  unsigned failCall = 0;
  bool closed = false;
  static uint64_t fnvHash64(const char* path, size_t len) { return len == 0 ? 0 : path[0]; }
  int fillEntryIdentities(const EntryTarget* targets, size_t count, EntryIdentity* identities, size_t identitiesCount,
                          size_t limit) {
    ++calls;
    if (calls == failCall) return -1;
    assert(count > 0 && count <= 48 && count == identitiesCount && limit == SIZE_MAX);
    for (size_t i = 0; i < count; ++i) {
      assert(i == 0 || targets[i - 1].hash <= targets[i].hash);
      const auto index = targets[i].index;
      assert(index < identitiesCount && identities[index].uncompressedSize == 0);
      const std::string_view queried(targets[i].path, targets[i].len);
      assert(targets[i].path[targets[i].len] == '\0');
      queries.emplace_back(queried);
      identities[index].uncompressedSize = queried == "zero" || queried == "missing" ? 0 : targets[i].len * 17;
    }
    return static_cast<int>(count);
  }
  void close() { closed = true; }
};
#include "SmallExactBatch.inc"

void runSmall(bool expectBatch, unsigned failAt = 0, unsigned rejectZipBatch = 0) {
  Input input;
  // Long names fill the byte buffer before the next batch reaches 48 targets.
  for (int i = 0; i < 16; ++i) input.items.emplace_back(200, 'z' - i);
  for (int i = 16; i < 98; ++i) input.items.push_back(std::to_string(98 - i));
  input.items[20] = "zero";
  input.items[60] = "missing";
  allocations = 0;
  failAllocation = failAt;
  ZipFile zip;
  zip.failCall = rejectZipBatch;
  const auto sizes = lookupSmallSpineSizes(input, input.items.size(), input.items.size(), zip, nullptr);
  assert(static_cast<bool>(sizes) == expectBatch);
  if (expectBatch) {
    assert(zip.calls > 2 && zip.queries.size() == input.items.size());
    for (size_t i = 0; i < input.items.size(); ++i) {
      const auto& path = input.items[i];
      assert(sizes[i] == (path == "zero" || path == "missing" ? 0 : path.size() * 17));
    }
  } else {
    assert(zip.calls == rejectZipBatch);
  }
}

int main() {
  Input longNames;
  longNames.items.resize(143, std::string(250, 'x'));
  ZipFile limited;
  const auto partial = lookupSmallSpineSizes(longNames, 143, 143, limited, nullptr);
  assert(partial && limited.calls == MAX_SMALL_SPINE_SCANS);
  assert(limited.queries.size() == 64 && partial[63] != 0 && partial[64] == 0 && partial[142] == 0);
  Input invalid;
  invalid.items = {std::string(2048, 'x')};
  assert(!lookupSmallSpineSizes(invalid, 1, 1, limited, nullptr));

  runSmall(true);
  runSmall(false, 1);
  runSmall(false, 2);
  runSmall(false, 0, 2);
  MemoryBudget::free = 4096;
  runSmall(false);
  assert(allocations == 0);
  MemoryBudget::free = 32768;
  MemoryBudget::largest = 1024;
  runSmall(false);
  assert(allocations == 0);
}
