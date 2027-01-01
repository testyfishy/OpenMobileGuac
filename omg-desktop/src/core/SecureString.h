#pragma once

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

namespace omg {

inline void secureWipe(void* ptr, size_t len) noexcept
{
    if (!ptr || len == 0) {
        return;
    }
#ifdef _WIN32
    SecureZeroMemory(ptr, len);
#else
    volatile uint8_t* p = static_cast<volatile uint8_t*>(ptr);
    for (size_t i = 0; i < len; ++i) {
        p[i] = 0;
    }
#endif
}

inline void secureWipeString(std::string& s) noexcept
{
    if (!s.empty()) {
        secureWipe(s.data(), s.size());
    }
    s.clear();
}

inline void secureWipeWString(std::wstring& s) noexcept
{
    if (!s.empty()) {
        secureWipe(s.data(), s.size() * sizeof(wchar_t));
    }
    s.clear();
}

// Move-only RAII wrapper around std::string that wipes memory on destruction and reassignment.
class SecureString {
public:
    explicit SecureString(std::string s = {}) noexcept
        : data_(std::move(s))
    {
        secureWipeString(s);
    }

    ~SecureString() noexcept
    {
        clear();
    }

    SecureString(const SecureString&) = delete;
    SecureString& operator=(const SecureString&) = delete;

    SecureString(SecureString&& other) noexcept
        : data_(std::move(other.data_))
    {
        secureWipeString(other.data_);
    }

    SecureString& operator=(SecureString&& other) noexcept
    {
        if (this != &other) {
            clear();
            data_ = std::move(other.data_);
            secureWipeString(other.data_);
        }
        return *this;
    }

    SecureString& operator=(std::string s) noexcept
    {
        clear();
        data_ = std::move(s);
        secureWipeString(s);
        return *this;
    }

    const std::string& str() const noexcept { return data_; }
    std::string_view view() const noexcept { return data_; }
    bool empty() const noexcept { return data_.empty(); }
    size_t size() const noexcept { return data_.size(); }

    void clear() noexcept
    {
        secureWipeString(data_);
    }

private:
    std::string data_;
};

} // namespace omg
