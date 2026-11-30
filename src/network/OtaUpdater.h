#pragma once

#include <atomic>
#include <cstdint>
#include <string>

class OtaUpdater {
  bool updateAvailable = false;
  std::string latestVersion;
  std::string otaUrl;
  std::string otaSha256;
  size_t otaSize = 0;
  size_t processedSize = 0;
  size_t totalSize = 0;

 public:
  // Progress covers both staging and flashing. A zero total is indeterminate.
  struct Progress {
    size_t processed = 0;
    size_t total = 0;
    int percentage() const {
      if (total == 0) return -1;
      if (processed >= total) return 100;
      return static_cast<int>(static_cast<uint64_t>(processed) * 100 / total);
    }
  };
  using ProgressCallback = void (*)(void* ctx);

  // Read on the install thread and publish a copy to the renderer.
  Progress currentProgress() const { return {processedSize, totalSize}; }

  enum OtaUpdaterError {
    OK = 0,
    NO_UPDATE,
    HTTP_ERROR,
    JSON_PARSE_ERROR,
    UPDATE_OLDER_ERROR,
    INTERNAL_UPDATE_ERROR,
    OOM_ERROR,
    CANCELLED_ERROR,
    HASH_MISMATCH_ERROR,
    WRONG_DEVICE_ERROR,
    SD_CARD_FULL_ERROR,
  };

  size_t getOtaSize() const { return otaSize; }

  OtaUpdater() = default;
  bool isUpdateNewer() const;
  const std::string& getLatestVersion() const;
  OtaUpdaterError checkForUpdate();
  OtaUpdaterError installUpdate(ProgressCallback onProgress = nullptr, void* ctx = nullptr,
                                std::atomic<bool>* cancelRequested = nullptr);
};
