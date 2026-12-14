#pragma once

#include <cstdint>
#include <string>

// No per-window names or titles are retained after this check.
bool lunePrivateApplication(const std::string &application, const std::string &exclusions);
bool lunePrivateSchema(uintptr_t session);
bool luneIsPrivateSchema(uintptr_t session);

// The caller must first close all Rime sessions and finalize librime.
std::string luneBackupUserDb(const std::string &rimeDir);
