// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: 2013 Dolphin Emulator Project
// SPDX-FileCopyrightText: 2014 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cctype>
#include <codecvt>
#include <locale>
#include <sstream>
#include <string_view>

#include "common/string_util.h"

#ifdef _WIN32
#include <windows.h>
#endif

#ifdef __ANDROID__
#include <common/fs/fs_android.h>
#endif

namespace Common {

/// Make a string lowercase
std::string ToLower(const std::string_view sv) {
    std::string str{sv};
    std::transform(str.begin(), str.end(), str.begin(),
                   [](auto const c) { return char(std::tolower(c)); });
    return str;
}

/// Make a string uppercase
std::string ToUpper(const std::string_view sv) {
    std::string str{sv};
    std::transform(str.begin(), str.end(), str.begin(),
                   [](auto const c) { return char(std::toupper(c)); });
    return str;
}

bool SplitPath(const std::string& full_path, std::string* _pPath, std::string* _pFilename,
               std::string* _pExtension) {
    if (full_path.empty())
        return false;

#ifdef __ANDROID__
    if (full_path[0] != '/') {
        *_pPath = Common::FS::Android::GetParentDirectory(full_path);
        *_pFilename = Common::FS::Android::GetFilename(full_path);
        return true;
    }
#endif

    std::size_t dir_end = full_path.find_last_of("/"
// windows needs the : included for something like just "C:" to be considered a directory
#ifdef _WIN32
                                                 "\\:"
#endif
    );
    if (std::string::npos == dir_end)
        dir_end = 0;
    else
        dir_end += 1;

    std::size_t fname_end = full_path.rfind('.');
    if (fname_end < dir_end || std::string::npos == fname_end)
        fname_end = full_path.size();

    if (_pPath)
        *_pPath = full_path.substr(0, dir_end);

    if (_pFilename)
        *_pFilename = full_path.substr(dir_end, fname_end - dir_end);

    if (_pExtension)
        *_pExtension = full_path.substr(fname_end);

    return true;
}

void SplitString(const std::string& str, const char delim, std::vector<std::string>& output) {
    std::istringstream iss(str);
    output.resize(1);

    while (std::getline(iss, *output.rbegin(), delim)) {
        output.emplace_back();
    }

    output.pop_back();
}

std::string TabsToSpaces(int tab_size, std::string in) {
    std::size_t i = 0;

    while ((i = in.find('\t')) != std::string::npos) {
        in.replace(i, 1, tab_size, ' ');
    }

    return in;
}

std::string ReplaceAll(std::string result, const std::string& src, const std::string& dest) {
    std::size_t pos = 0;

    if (src == dest)
        return result;

    while ((pos = result.find(src, pos)) != std::string::npos) {
        result.replace(pos, src.size(), dest);
        pos += dest.length();
    }

    return result;
}

namespace {
// Given error strings, the conversion returns them for input it cannot convert instead of
// throwing: the text can come from a guest (names, keyboard text). libc++ throws all the same
// when they are empty, so they hold U+FFFD, the replacement character.
using UTF8UTF16Convert = std::wstring_convert<std::codecvt_utf8_utf16<char16_t>, char16_t>;
UTF8UTF16Convert MakeUTF8UTF16Convert() {
    return UTF8UTF16Convert{"\xEF\xBF\xBD", u"\uFFFD"};
}
} // Anonymous namespace

bool IsValidUTF8(std::string_view input) {
    std::size_t at = 0;
    while (at < input.size()) {
        const auto byte = [&](std::size_t index) { return static_cast<u8>(input[index]); };
        const u8 lead = byte(at);
        if (lead < 0x80) {
            ++at;
            continue;
        }
        // The length a lead byte gives, and the range its first continuation byte must lie in:
        // narrower after E0, ED, F0 and F4, which excludes overlong forms, the encoded surrogates
        // U+D800 to U+DFFF and code points past U+10FFFF.
        std::size_t length = 0;
        u8 low = 0x80;
        u8 high = 0xBF;
        if (lead >= 0xC2 && lead <= 0xDF) {
            length = 2;
        } else if (lead >= 0xE0 && lead <= 0xEF) {
            length = 3;
            low = lead == 0xE0 ? 0xA0 : 0x80;
            high = lead == 0xED ? 0x9F : 0xBF;
        } else if (lead >= 0xF0 && lead <= 0xF4) {
            length = 4;
            low = lead == 0xF0 ? 0x90 : 0x80;
            high = lead == 0xF4 ? 0x8F : 0xBF;
        } else {
            return false; // A continuation byte, an overlong two-byte lead (C0, C1), or F5 to FF.
        }
        if (input.size() - at < length) {
            return false; // Cut short.
        }
        if (byte(at + 1) < low || byte(at + 1) > high) {
            return false;
        }
        for (std::size_t index = 2; index < length; ++index) {
            if (byte(at + index) < 0x80 || byte(at + index) > 0xBF) {
                return false;
            }
        }
        at += length;
    }
    return true;
}

bool IsValidUTF16(std::u16string_view input) {
    for (std::size_t at = 0; at < input.size(); ++at) {
        const char16_t unit = input[at];
        if (unit >= 0xDC00 && unit <= 0xDFFF) {
            return false; // A low surrogate with no high one before it.
        }
        if (unit >= 0xD800 && unit <= 0xDBFF) {
            if (at + 1 == input.size() || input[at + 1] < 0xDC00 || input[at + 1] > 0xDFFF) {
                return false; // A high surrogate with no low one after it.
            }
            ++at;
        }
    }
    return true;
}

// Input that is not well formed is checked here rather than left to the library: what
// std::wstring_convert does with it differs between standard libraries (an error, the surrogate's
// own encoding, or what comes before a cut), so the result would depend on the platform. Text
// that is not well formed converts to a single U+FFFD everywhere. The error strings stay as a
// backstop, so the library never throws.
std::string UTF16ToUTF8(std::u16string_view input) {
    if (!IsValidUTF16(input)) {
        return "\xEF\xBF\xBD";
    }
    auto convert = MakeUTF8UTF16Convert();
    return convert.to_bytes(input.data(), input.data() + input.size());
}

std::u16string UTF8ToUTF16(std::string_view input) {
    if (!IsValidUTF8(input)) {
        return u"\uFFFD";
    }
    auto convert = MakeUTF8UTF16Convert();
    return convert.from_bytes(input.data(), input.data() + input.size());
}

std::u32string UTF8ToUTF32(std::string_view input) {
    std::wstring_convert<std::codecvt_utf8<char32_t>, char32_t> convert;
    return convert.from_bytes(input.data(), input.data() + input.size());
}

#ifdef _WIN32
static std::wstring CPToUTF16(u32 code_page, std::string_view input) {
    const auto size =
        MultiByteToWideChar(code_page, 0, input.data(), static_cast<int>(input.size()), nullptr, 0);

    if (size == 0) {
        return {};
    }

    std::wstring output(size, L'\0');

    if (size != MultiByteToWideChar(code_page, 0, input.data(), static_cast<int>(input.size()),
                                    &output[0], static_cast<int>(output.size()))) {
        output.clear();
    }

    return output;
}

std::string UTF16ToUTF8(std::wstring_view input) {
    const auto size = WideCharToMultiByte(CP_UTF8, 0, input.data(), static_cast<int>(input.size()),
                                          nullptr, 0, nullptr, nullptr);
    if (size == 0) {
        return {};
    }

    std::string output(size, '\0');

    if (size != WideCharToMultiByte(CP_UTF8, 0, input.data(), static_cast<int>(input.size()),
                                    &output[0], static_cast<int>(output.size()), nullptr,
                                    nullptr)) {
        output.clear();
    }

    return output;
}

std::wstring UTF8ToUTF16W(std::string_view input) {
    return CPToUTF16(CP_UTF8, input);
}

#endif

std::u16string U16StringFromBuffer(const u16* input, std::size_t length) {
    return std::u16string(reinterpret_cast<const char16_t*>(input), length);
}

std::string StringFromFixedZeroTerminatedBuffer(std::string_view buffer, std::size_t max_len) {
    std::size_t len = 0;
    while (len < buffer.length() && len < max_len && buffer[len] != '\0') {
        ++len;
    }
    return std::string(buffer.begin(), buffer.begin() + len);
}

std::u16string UTF16StringFromFixedZeroTerminatedBuffer(std::u16string_view buffer,
                                                        std::size_t max_len) {
    std::size_t len = 0;
    while (len < buffer.length() && len < max_len && buffer[len] != '\0') {
        ++len;
    }
    return std::u16string(buffer.begin(), buffer.begin() + len);
}

std::string StringFromFixedZeroTerminatedBuffer(const char* buffer, std::size_t max_len) {
    return StringFromFixedZeroTerminatedBuffer(std::string_view{buffer, max_len}, max_len);
}

std::u16string UTF16StringFromFixedZeroTerminatedBuffer(const char16_t* buffer,
                                                        std::size_t max_len) {
    return UTF16StringFromFixedZeroTerminatedBuffer(std::u16string_view{buffer, max_len}, max_len);
}

} // namespace Common
