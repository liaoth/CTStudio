#pragma once

#include <filesystem>
#include <string>

namespace ct::security::offline {

// Standalone offline maintenance recovery entrypoint invoked ONLY by the explicit
// `--recover-auth-store` CLI workflow when an administrator has physical/OS access and
// `users.json` is confirmed corrupted (`!UserAuthService::isStoreAvailable()`).
// Never call this from interactive UI or runtime service sessions, and it unconditionally
// refuses to reset healthy credential stores.
bool recoverCorruptedStoreViaOfflineMaintenance(const std::filesystem::path &storePath,
                                                 const std::string &reason,
                                                 std::string *error = nullptr);

} // namespace ct::security::offline
