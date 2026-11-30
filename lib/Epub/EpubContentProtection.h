#pragma once

#include <ContentProtection.h>

struct CancellationCheck;

namespace freeink::content {
std::unique_ptr<ContentDecryptor> openProtectedBook(const std::string& epubPath, std::string& error,
                                                   const CancellationCheck* cancellation);
}  // namespace freeink::content
