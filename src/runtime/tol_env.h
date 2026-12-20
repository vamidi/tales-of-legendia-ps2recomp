#pragma once

// Small, safe wrapper around the process environment.
//
// Why this exists
// ---------------
// The port used std::getenv() everywhere. MSVC marks it deprecated (C4996) because it is unsafe:
// it returns a raw pointer with no size, so a caller cannot tell a truncated/empty value from a
// real one and there is no bounds-checked way to read the value. The replacement on Windows is
// getenv_s(), which takes a buffer size and reports the required size.
//
// All port environment variables are read through this header so:
//   * getenv_s() is called in exactly one place (detail::readFresh);
//   * the behaviour of "is TOL_FOO set?" (present) is identical everywhere;
//   * lookups are cached. The launcher sets the environment before the process starts and never
//     mutates it afterwards, so caching is safe and avoids paying a CRT lock on every guest
//     callback (TOL_TRACE_ORDER and friends were measured as hot-path costs before they were
//     hoisted).
//
// Value conventions (unchanged from the old std::getenv call sites):
//   * present("X")  -> true when the variable is defined with a non-empty value. On Windows an
//                      empty variable is effectively absent (getenv_s reports required size 0 for
//                      both), which matches how `set TOL_FOO=` behaves in cmd.exe.
//   * cstr("X")     -> the value, or nullptr when unset. The pointer is owned by the lookup cache
//                      and remains valid for the lifetime of the process (std::map nodes are
//                      stable), which lets callers keep the historical `const char *v = ...; if
//                      (v != nullptr)` shape without worrying about lifetime.
//   * str("X", def) -> std::string value (def when unset/empty); convenient for paths and specs.
//   * integer / unsignedInteger / real -> parsed value (base 0, so 0x.. works) or the supplied fallback.
//
// On non-Windows hosts (the tree has a portable CMake path) there is no getenv_s in the standard
// library, so readFresh falls back to std::getenv there. The shipping target is Windows x64.

#include <cstddef>
#include <cstdlib>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace tol::env
{
    namespace detail
    {
        // One raw lookup. Returns std::nullopt when the variable is not defined (or has an empty
        // value, see the note above). This is the ONLY call to getenv_s / getenv in the port.
        inline std::optional<std::string> readFresh(const char *name)
        {
            if (name == nullptr || *name == '\0')
                return std::nullopt;

#if defined(_WIN32)
            // First call asks for the required buffer size (including the terminating NUL). For an
            // unset or empty variable getenv_s leaves the size at 0.
            std::size_t required = 0u;
            if (getenv_s(&required, nullptr, 0u, name) != 0 || required == 0u)
                return std::nullopt;

            // Second call fills an exactly sized buffer. `required` counts the NUL terminator.
            std::vector<char> buffer(required, '\0');
            std::size_t written = 0u;
            if (getenv_s(&written, buffer.data(), buffer.size(), name) != 0 || written == 0u)
                return std::nullopt;
            return std::string(buffer.data());
#else
            const char *value = std::getenv(name);
            if (value == nullptr || *value == '\0')
                return std::nullopt;
            return std::string(value);
#endif
        }

        // Thread-safe, write-once cache. std::map is used deliberately: references (and therefore
        // c_str() pointers) to its elements stay valid across later insertions, so callers can hold
        // the returned pointer for the whole process. The mutex only guards the first lookup of
        // each name; the host movie worker thread and the EE thread can both read variables.
        inline const std::optional<std::string> &lookup(const char *name)
        {
            static std::mutex mutex;
            static std::map<std::string, std::optional<std::string>> cache;
            const std::string key = (name != nullptr) ? std::string(name) : std::string();
            std::lock_guard<std::mutex> lock(mutex);
            auto it = cache.find(key);
            if (it == cache.end())
                it = cache.emplace(key, readFresh(name)).first;
            return it->second;
        }
    } // namespace detail

    // True when the variable is defined (and non-empty on Windows).
    inline bool present(const char *name)
    {
        return detail::lookup(name).has_value();
    }

    // Value as a stable C string, or nullptr when the variable is unset.
    inline const char *cstr(const char *name)
    {
        const auto &value = detail::lookup(name);
        return value ? value->c_str() : nullptr;
    }

    // Value as std::string, or `fallback` when unset.
    inline std::string str(const char *name, const char *fallback = "")
    {
        const auto &value = detail::lookup(name);
        return value ? *value : std::string(fallback != nullptr ? fallback : "");
    }

    // Optional copy of the value: empty = unset.
    inline std::optional<std::string> find(const char *name)
    {
        return detail::lookup(name);
    }

    // Parses a signed integer (strtoll base 0: decimal, 0x hex, 0 octal). Returns `fallback` when the
    // variable is unset or contains no digits.
    inline long long integer(const char *name, long long fallback)
    {
        const auto &value = detail::lookup(name);
        if (!value || value->empty())
            return fallback;
        char *end = nullptr;
        const long long parsed = std::strtoll(value->c_str(), &end, 0);
        return end != value->c_str() ? parsed : fallback;
    }

    // Parses an unsigned integer (strtoull base 0), e.g. file offsets in TOL_IPU_HOST_OFFSET.
    inline unsigned long long unsignedInteger(const char *name, unsigned long long fallback)
    {
        const auto &value = detail::lookup(name);
        if (!value || value->empty())
            return fallback;
        char *end = nullptr;
        const unsigned long long parsed = std::strtoull(value->c_str(), &end, 0);
        return end != value->c_str() ? parsed : fallback;
    }

    // Parses a floating-point value (time scaling / ms holds). Returns `fallback` when unset or
    // when the text does not start with a number.
    inline double real(const char *name, double fallback)
    {
        const auto &value = detail::lookup(name);
        if (!value || value->empty())
            return fallback;
        char *end = nullptr;
        const double parsed = std::strtod(value->c_str(), &end);
        return end != value->c_str() ? parsed : fallback;
    }
} // namespace tol::env
