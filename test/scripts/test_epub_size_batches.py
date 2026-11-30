#!/usr/bin/env python3
"""Compile the actual metadata batch loop with fault-injectable storage seams."""
from pathlib import Path
import re
import os
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
source = (ROOT / 'lib/Epub/Epub/BookMetadataCache.cpp').read_text()
start = source.index('  if (spineCount >= LARGE_SPINE_THRESHOLD) {', source.index('bool BookMetadataCache::buildBookBin'))
end = source.index('  uint32_t cumSize = 0;', start)
compiler = shlex.split(os.environ.get('CXX', 'c++'))
sanitizers = [] if os.environ.get('CROSSINK_TEST_SANITIZERS') == '0' else ['-fsanitize=address,undefined']
constant = re.search(r'constexpr size_t MAX_SIZE_LOOKUP_TARGETS = \d+;', source).group()
with tempfile.TemporaryDirectory(prefix='crossink-size-batches-') as tmp:
    root = Path(tmp)
    (root / 'SizeLookup.inc').write_text(constant + '\n' + source[start:end])
    (root / 'Arena.h').write_text('''#pragma once
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <vector>
class Arena {
 public:
  unsigned failAllocation = 0;
  std::vector<size_t> allocations;
  std::vector<void*> buffers;
  void* alloc(size_t bytes, size_t) {
    allocations.push_back(bytes);
    if (allocations.size() == failAllocation) return nullptr;
    void* buffer = std::malloc(bytes);
    buffers.push_back(buffer);
    return buffer;
  }
  ~Arena() { for (void* buffer : buffers) std::free(buffer); }
};
''')
    executable = root / 'test'
    subprocess.run([*compiler, '-std=c++20', '-Wall', '-Wextra', *sanitizers,
                    '-I' + str(root), '-I' + str(ROOT / 'lib/Memory'),
                    str(ROOT / 'test/epub_size_batches/BatchLookupTest.cpp'), '-o', str(executable)], check=True)
    subprocess.run([str(executable)], check=True)
    helper = source.index('constexpr int SMALL_SPINE_BATCH_LIMIT')
    helper_end = source.index('}  // namespace', helper)
    (root / 'SmallExactBatch.inc').write_text(source[helper:helper_end])
    subprocess.run([*compiler, '-std=c++20', '-Wall', '-Wextra', *sanitizers,
                    '-I' + str(root), '-I' + str(ROOT / 'lib/Memory'),
                    str(ROOT / 'test/epub_size_batches/SmallExactBatchTest.cpp'),
                    '-o', str(executable)], check=True)
    subprocess.run([str(executable)], check=True)
    zip_source = (ROOT / 'lib/ZipFile/ZipFile.cpp').read_text()
    strict_start = zip_source.index('int ZipFile::fillEntryIdentities(')
    strict_end = zip_source.index('uint8_t* ZipFile::readFileToMemory', strict_start)
    (root / 'ProductionStrictLookup.inc').write_text(zip_source[strict_start:strict_end])
    subprocess.run([*compiler, '-std=c++20', '-Wall', '-Wextra', *sanitizers,
                    '-I' + str(root), '-I' + str(ROOT / 'lib/Memory'), str(ROOT / 'test/zip_entry_identities/StrictLookupTest.cpp'),
                    '-o', str(executable)], check=True)
    subprocess.run([str(executable)], check=True)

print('PASS: batch boundaries through 65,535 entries, duplicates, missing entries, allocation failure cleanup; exact matching with forced hash collisions, zero sizes, duplicate and suspect ZIP directories')
