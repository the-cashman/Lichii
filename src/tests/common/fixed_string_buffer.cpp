// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstddef>
#include <new>
#include <string>

#include <catch2/catch_test_macros.hpp>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

#include "common/string_util.h"
#include "core/file_sys/control_metadata.h"

namespace {

// Two pages, the second one inaccessible: an object placed to end where the first page ends is
// followed by memory that faults when read, so a read past the object's end stops the test.
class GuardedPage {
public:
    GuardedPage() {
#ifdef _WIN32
        SYSTEM_INFO info{};
        GetSystemInfo(&info);
        page_size = info.dwPageSize;
        base = static_cast<std::byte*>(
            VirtualAlloc(nullptr, page_size * 2, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        DWORD old{};
        guarded = base != nullptr &&
                  VirtualProtect(base + page_size, page_size, PAGE_NOACCESS, &old) != 0;
#else
        page_size = static_cast<std::size_t>(sysconf(_SC_PAGESIZE));
        void* const map = mmap(nullptr, page_size * 2, PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        base = map == MAP_FAILED ? nullptr : static_cast<std::byte*>(map);
        guarded = base != nullptr && mprotect(base + page_size, page_size, PROT_NONE) == 0;
#endif
    }
    ~GuardedPage() {
        if (base == nullptr) {
            return;
        }
#ifdef _WIN32
        VirtualFree(base, 0, MEM_RELEASE);
#else
        munmap(base, page_size * 2);
#endif
    }
    GuardedPage(const GuardedPage&) = delete;
    GuardedPage& operator=(const GuardedPage&) = delete;

    /// A T made at the end of the accessible page, its last byte right before the guard.
    template <typename T>
    T* MakeAtEnd() {
        static_assert(sizeof(T) % alignof(T) == 0);
        return new (base + page_size - sizeof(T)) T{};
    }

    bool guarded = false;

private:
    std::byte* base = nullptr;
    std::size_t page_size = 0;
};

} // namespace

TEST_CASE("A fixed field with no NUL is read only up to its size", "[common][string_util]") {
    GuardedPage page;
    REQUIRE(page.guarded);
    auto* const field = page.MakeAtEnd<std::array<char, 16>>();
    field->fill('a');
    // A pointer and the field's size, as the callers pass them.
    CHECK(Common::StringFromFixedZeroTerminatedBuffer(field->data(), field->size()) ==
          std::string(16, 'a'));
}

TEST_CASE("A fixed UTF-16 field with no NUL is read only up to its size",
          "[common][string_util]") {
    GuardedPage page;
    REQUIRE(page.guarded);
    auto* const field = page.MakeAtEnd<std::array<char16_t, 8>>();
    field->fill(u'a');
    CHECK(Common::UTF16StringFromFixedZeroTerminatedBuffer(field->data(), field->size()) ==
          std::u16string(8, u'a'));
}

TEST_CASE("A fixed field ends at its first NUL or at its size, whatever follows it",
          "[common][string_util]") {
    struct Fields {
        std::array<char, 4> field;
        std::array<char, 4> after;
    };
    Fields fields{{'a', 'b', 'c', 'd'}, {'e', 'f', 'g', '\0'}};
    CHECK(Common::StringFromFixedZeroTerminatedBuffer(fields.field.data(), fields.field.size()) ==
          "abcd");
    fields.field[2] = '\0';
    CHECK(Common::StringFromFixedZeroTerminatedBuffer(fields.field.data(), fields.field.size()) ==
          "ab");
    CHECK(Common::StringFromFixedZeroTerminatedBuffer(fields.field.data(), 0).empty());
}

TEST_CASE("A NACP language entry's names with no NUL are read only up to their fields",
          "[common][string_util]") {
    GuardedPage page;
    REQUIRE(page.guarded);
    auto* const entry = page.MakeAtEnd<FileSys::LanguageEntry>();
    entry->application_name.fill('n');
    entry->developer_name.fill('d');
    CHECK(entry->GetApplicationName() == std::string(entry->application_name.size(), 'n'));
    CHECK(entry->GetDeveloperName() == std::string(entry->developer_name.size(), 'd'));
}
