#pragma once

// Optional cooperative checkpoint for a caller-owned operation. The callback
// may yield, so call it between filesystem operations, with no mutex held.
struct CancellationCheck {
  void* context;
  bool (*poll)(void*);

  static bool requested(const CancellationCheck* check) {
    return check && check->poll(check->context);
  }
};
