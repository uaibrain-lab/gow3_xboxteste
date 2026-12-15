#pragma once
#include <cstdlib>
#include <cstring>

/// A private copy of an environment variable for a function-local static, or nullptr. getenv's own
/// pointer dies when the variable changes: an embedding host restores its environment after every
/// game session and boots the next one in the same process.
inline const char* SpartanEnvCopy(const char* name) {
    const char* value = std::getenv(name);
    if (!value) return nullptr;
    const size_t size = std::strlen(value) + 1;
    return static_cast<const char*>(std::memcpy(new char[size], value, size));
}
