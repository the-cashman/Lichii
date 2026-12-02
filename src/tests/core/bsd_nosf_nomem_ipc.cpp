// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <optional>
#include <span>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "core/hle/ipc.h"
#include "core/hle/kernel/k_event.h"
#include "core/hle/kernel/k_readable_event.h"
#include "core/hle/kernel/k_scheduler.h"
#include "core/hle/service/server_manager.h"
#include "core/hle/service/sockets/bsd.h"
#include "core/internal_network/network.h"
#include "tests/audio_core/sysmix_test_context.h"

#ifdef _WIN32
#undef GetObject
#endif

namespace {

constexpr u32 OutMagic = 0x4f434653;

struct Buffer {
    u64 address;
    u64 size;
};

struct NoMemHeader {
    std::array<u8, 28> name;
    u32 name_length;
    s32 vector_count;
    u32 control_length;
    s32 flags;
};

struct NoMemRequest {
    s32 socket;
    s32 protocol;
    s32 flags;
    std::array<NoMemHeader, 7> messages;
};
static_assert(sizeof(NoMemRequest) == 0x140);

NoMemRequest MakeNoMemRequest(s32 socket, s32 protocol, s32 flags) {
    NoMemRequest request{};
    request.socket = socket;
    request.protocol = protocol;
    request.flags = flags;
    std::memset(request.messages.data(), 0xff, sizeof(request.messages));
    return request;
}

} // namespace

TEST_CASE("BSD Switch 2 NoSf eventfds and NoMem messages", "[sockets][ipc]") {
    Network::NetworkInstance network_instance;
    SysmixTests::Context context;
    auto& kernel = context.system.Kernel();
    auto& handles = context.process->GetHandleTable();
    REQUIRE(handles.Initialize(kernel, 32).IsSuccess());
    SCOPE_EXIT {
        handles.Finalize(kernel);
    };
    Kernel::KThread client{kernel};
    Kernel::KAutoObject::Create(&client);
    REQUIRE(Kernel::KThread::InitializeDummyThread(context.system, &client, &*context.process)
                .IsSuccess());
    SCOPE_EXIT {
        context.process->UnregisterThread(kernel, &client);
        context.process->Close(kernel);
        kernel.UnregisterKernelObject(&client);
    };
    std::optional<std::jthread> server_thread;
    Service::ServerManager server{context.system};
    std::optional<Service::Sockets::BSD_USA> service;
    kernel
        .RunOnHostCoreProcess("bsd-nosf-notifier",
                              [&] {
                                  service.emplace(context.system, "bsd:u", true,
                                                  Service::Sockets::BSD_USA::CreateSelectNotifier(
                                                      context.system, server));
                              })
        .join();
    server_thread.emplace(
        kernel.RunOnHostCoreProcess("bsd-nosf-test", [&] { server.LoopProcess(); }));
    auto manager = std::make_shared<Service::SessionRequestManager>(kernel, server);

    using Words = std::array<u32, IPC::COMMAND_BUFFER_LENGTH>;
    // Sends command with raw words and A (in) and B (out) buffers. The reply's copy handles go
    // to the client's table; data indexes its CMIF header.
    struct Reply {
        Words words;
        size_t data;
        s32 ret() const {
            return static_cast<s32>(words[data + 4]);
        }
        u32 bsd_errno() const {
            return words[data + 5];
        }
        u32 raw(size_t index) const {
            return words[data + 4 + index];
        }
    };
    const auto call = [&](u32 command, std::span<const u32> raw, std::span<const Buffer> in,
                          std::span<const Buffer> out) {
        Words words{};
        IPC::CommandHeader header{};
        header.type.Assign(IPC::CommandType::Request);
        header.enable_handle_descriptor.Assign(1);
        header.num_buf_a_descriptors.Assign(static_cast<u32>(in.size()));
        header.num_buf_b_descriptors.Assign(static_cast<u32>(out.size()));
        size_t offset = 5;
        const size_t cmif = (offset + 3 * (in.size() + out.size()) + 3) & ~size_t{3};
        header.data_size.Assign(
            static_cast<u32>(cmif - (offset + 3 * (in.size() + out.size())) + 4 + raw.size()));
        std::memcpy(words.data(), &header, sizeof(header));
        IPC::HandleDescriptorHeader handle_header{};
        handle_header.send_current_pid.Assign(1);
        std::memcpy(words.data() + 2, &handle_header, sizeof(handle_header));
        for (const auto& buffers : {in, out}) {
            for (const Buffer& buffer : buffers) {
                IPC::BufferDescriptorABW descriptor{};
                descriptor.size_bits_0_31 = static_cast<u32>(buffer.size);
                descriptor.address_bits_0_31 = static_cast<u32>(buffer.address);
                std::memcpy(words.data() + offset, &descriptor, sizeof(descriptor));
                offset += 3;
            }
        }
        words[cmif] = 0x49434653;
        words[cmif + 2] = command;
        std::copy(raw.begin(), raw.end(), words.begin() + cmif + 4);

        Service::HLERequestContext request{kernel, context.Memory(), nullptr, &client};
        request.SetSessionRequestManager(manager);
        REQUIRE(request.PopulateFromIncomingCommandBuffer(words.data()).IsSuccess());
        service->InvokeRequest(request);
        REQUIRE(request.WriteToOutgoingCommandBuffer().IsSuccess());
        Reply reply{};
        std::copy_n(request.CommandBuffer(), reply.words.size(), reply.words.begin());
        const auto magic = std::find(reply.words.begin(), reply.words.end(), OutMagic);
        REQUIRE(magic != reply.words.end());
        reply.data = static_cast<size_t>(magic - reply.words.begin());
        REQUIRE(reply.words[reply.data + 2] == ResultSuccess.raw);
        return reply;
    };
    u8* const memory = context.backing;
    constexpr u64 Base = SysmixTests::Context::Base;

    SECTION("a signal on a NoSf entry's event adds 1 to its eventfd") {
        constexpr u32 NonBlocking = 4;
        constexpr u32 Again = 11;
        const Reply pair = call(41, std::array{0u}, {}, {});
        REQUIRE(pair.ret() == 0);
        // The handle descriptor follows the header: the six copy handles, writable then readable.
        const u32 handle_count = (pair.words[2] >> 1) & 0xf;
        REQUIRE(handle_count == 6);
        auto event = handles.GetObject<Kernel::KEvent>(kernel, pair.words[3]);
        auto readable = handles.GetObject<Kernel::KReadableEvent>(kernel, pair.words[4]);
        REQUIRE(event.IsNotNull());
        REQUIRE(readable.IsNotNull());
        CHECK(&event->GetReadableEvent() == readable.GetPointerUnsafe());

        // flags, entry, initval
        const Reply created = call(39, std::array{NonBlocking, 0u, 0u, 0u}, {}, {});
        REQUIRE(created.ret() >= 0);
        const u32 fd = static_cast<u32>(created.ret());
        SCOPE_EXIT {
            call(26, std::array{fd}, {}, {});
        };
        const std::array out{Buffer{Base, 8}};
        const auto read = [&] { return call(25, std::array{fd}, {}, out); };
        const auto counter = [&] {
            u64 value;
            std::memcpy(&value, memory, sizeof(value));
            return value;
        };

        const Reply empty = read();
        CHECK(empty.ret() == -1);
        CHECK(empty.bsd_errno() == Again);

        REQUIRE(event->Signal(kernel).IsSuccess());
        {
            Kernel::KScopedSchedulerLock lock{kernel};
            CHECK(readable->IsSignaled(kernel));
        }
        REQUIRE(readable->Reset(kernel).IsSuccess());
        const Reply one = read();
        CHECK(one.ret() == 8);
        CHECK(counter() == 1);

        REQUIRE(event->Signal(kernel).IsSuccess());
        REQUIRE(readable->Reset(kernel).IsSuccess());
        REQUIRE(event->Signal(kernel).IsSuccess());
        CHECK(read().ret() == 8);
        CHECK(counter() == 2);

        // Entries of a pair not created yet take no eventfd.
        const Reply missing = call(39, std::array{0u, 3u, 0u, 0u}, {}, {});
        CHECK(missing.ret() == -1);
        CHECK(missing.bsd_errno() == 22);
    }

    SECTION("NoMem messages go out and come back through the call's vectors") {
        constexpr u32 Inet = 2;
        constexpr u32 Dgram = 2;
        constexpr u32 Udp = 17;
        constexpr u32 SolSocket = 0xffff;
        const Reply socket = call(2, std::array{Inet, Dgram, Udp}, {}, {});
        REQUIRE(socket.ret() >= 0);
        const u32 fd = static_cast<u32>(socket.ret());
        SCOPE_EXIT {
            call(26, std::array{fd}, {}, {});
        };

        // The SDK reads SO_PROTOCOL before every NoMem call.
        const std::array option{Buffer{Base + 0x10, 4}};
        REQUIRE(call(17, std::array{fd, SolSocket, 0x1016u}, {}, option).ret() == 0);
        u32 protocol;
        std::memcpy(&protocol, memory + 0x10, sizeof(protocol));
        CHECK(protocol == Udp);
        REQUIRE(call(17, std::array{fd, SolSocket, 0x1008u}, {}, option).ret() == 0);
        std::memcpy(&protocol, memory + 0x10, sizeof(protocol));
        CHECK(protocol == Dgram);

        const std::array<u8, 16> loopback{16, 2, 0, 0, 127, 0, 0, 1};
        std::copy(loopback.begin(), loopback.end(), memory);
        REQUIRE(call(13, std::array{fd}, std::array{Buffer{Base, 16}}, {}).ret() == 0);
        REQUIRE(call(16, std::array{fd}, {}, std::array{Buffer{Base, 16}}).ret() == 0);
        std::array<u8, 16> self{};
        std::copy_n(memory, self.size(), self.begin());
        REQUIRE((self[2] | self[3]) != 0);

        // One message of two iovs to the socket's own address.
        NoMemRequest send = MakeNoMemRequest(static_cast<s32>(fd), Udp, 0);
        std::copy(self.begin(), self.end(), send.messages[0].name.begin());
        send.messages[0].name_length = 16;
        send.messages[0].vector_count = 2;
        send.messages[0].control_length = 0;
        send.messages[0].flags = 0;
        std::memcpy(memory, &send, sizeof(send));
        std::memcpy(memory + 0x200, "hello ", 6);
        std::memcpy(memory + 0x300, "world", 5);
        std::array<Buffer, 8> in{};
        in[0] = {Base, sizeof(send)};
        in[1] = {Base + 0x200, 6};
        in[2] = {Base + 0x300, 5};
        const Reply sent = call(42, {}, in, {});
        REQUIRE(sent.ret() == 1);
        CHECK(sent.bsd_errno() == 0);
        CHECK(sent.raw(2) == 11);

        constexpr s32 DontWait = 0x80;
        NoMemRequest receive = MakeNoMemRequest(static_cast<s32>(fd), Udp, DontWait);
        receive.messages[0].name_length = 16;
        receive.messages[0].vector_count = 2;
        receive.messages[0].control_length = 0;
        receive.messages[0].flags = 0;
        std::memcpy(memory, &receive, sizeof(receive));
        std::array<Buffer, 7> out{};
        out[0] = {Base + 0x1000, 7 * 28};
        out[1] = {Base + 0x1200, 4};
        out[2] = {Base + 0x1300, 32};
        std::fill_n(memory + 0x1000, 0x400, u8{0});
        const std::array<u32, 4> no_timeout{};
        Reply received{};
        for (int attempt = 0; attempt < 50; ++attempt) {
            received = call(43, no_timeout, std::array{Buffer{Base, sizeof(receive)}}, out);
            if (received.ret() != -1) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{10});
        }
        REQUIRE(received.ret() == 1);
        CHECK(received.raw(2) == 11);
        CHECK(std::memcmp(memory + 0x1200, "hell", 4) == 0);
        CHECK(std::memcmp(memory + 0x1300, "o world", 7) == 0);
        // The source address goes to vector 0.
        CHECK(memory[0x1001] == 2);
        CHECK(std::equal(self.begin() + 2, self.begin() + 8, memory + 0x1002));
    }

    SECTION("a split TCP message's later parts do not wait") {
        constexpr u32 Inet = 2;
        constexpr u32 Stream = 1;
        constexpr u32 Tcp = 6;
        const auto open = [&] {
            const Reply socket = call(2, std::array{Inet, Stream, Tcp}, {}, {});
            REQUIRE(socket.ret() >= 0);
            return static_cast<u32>(socket.ret());
        };
        const u32 listener = open();
        SCOPE_EXIT {
            call(26, std::array{listener}, {}, {});
        };
        const std::array<u8, 16> loopback{16, 2, 0, 0, 127, 0, 0, 1};
        std::copy(loopback.begin(), loopback.end(), memory);
        REQUIRE(call(13, std::array{listener}, std::array{Buffer{Base, 16}}, {}).ret() == 0);
        REQUIRE(call(16, std::array{listener}, {}, std::array{Buffer{Base, 16}}).ret() == 0);
        REQUIRE(call(18, std::array{listener, 1u}, {}, {}).ret() == 0);
        const u32 peer = open();
        SCOPE_EXIT {
            call(26, std::array{peer}, {}, {});
        };
        REQUIRE(call(14, std::array{peer}, std::array{Buffer{Base, 16}}, {}).ret() == 0);
        const Reply accepted = call(12, std::array{listener}, {}, std::array{Buffer{Base, 16}});
        REQUIRE(accepted.ret() >= 0);
        const u32 fd = static_cast<u32>(accepted.ret());
        SCOPE_EXIT {
            call(26, std::array{fd}, {}, {});
        };
        std::memcpy(memory + 0x200, "ping", 4);
        REQUIRE(call(24, std::array{peer}, std::array{Buffer{Base + 0x200, 4}}, {}).ret() == 4);

        // The SDK's second part of a message carries MSG_DONTWAIT in its own header.
        constexpr s32 DontWait = 0x80;
        NoMemRequest receive = MakeNoMemRequest(static_cast<s32>(fd), Tcp, 0);
        receive.messages[0].name_length = 0;
        receive.messages[0].vector_count = 1;
        receive.messages[0].control_length = 0;
        receive.messages[0].flags = 0;
        receive.messages[1] = receive.messages[0];
        receive.messages[1].flags = DontWait;
        std::memcpy(memory, &receive, sizeof(receive));
        std::array<Buffer, 7> out{};
        out[0] = {Base + 0x1000, 4};
        out[1] = {Base + 0x1100, 8};
        // The socket blocks: only the first part may wait, so the data must be there first.
        std::this_thread::sleep_for(std::chrono::milliseconds{100});
        const std::array<u32, 4> no_timeout{};
        const Reply received =
            call(43, no_timeout, std::array{Buffer{Base, sizeof(receive)}}, out);
        REQUIRE(received.ret() == 1);
        CHECK(received.raw(2) == 4);
        CHECK(std::memcmp(memory + 0x1000, "ping", 4) == 0);
    }

    // gRPC's wakeup fd: an availability check with EventFd(0, 0) and Close, then
    // EventFd(0, EFD_NONBLOCK | EFD_CLOEXEC) = 6, which it drains until EAGAIN.
    SECTION("gRPC's wakeup eventfd") {
        constexpr u32 Again = 11;
        constexpr u32 PollIn = 1;
        const Reply probe = call(31, std::array{0u, 0u, 0u, 0u}, {}, {});
        REQUIRE(probe.ret() >= 0);
        CHECK(call(26, std::array{static_cast<u32>(probe.ret())}, {}, {}).ret() == 0);

        const Reply created = call(31, std::array{6u, 0u, 0u, 0u}, {}, {});
        REQUIRE(created.ret() >= 0);
        const u32 fd = static_cast<u32>(created.ret());
        SCOPE_EXIT {
            call(26, std::array{fd}, {}, {});
        };
        // F_GETFL shows O_NONBLOCK.
        CHECK(call(20, std::array{fd, 3u, 0u}, {}, {}).ret() == 0x800);

        const std::array value{Buffer{Base, 8}};
        const Reply empty = call(25, std::array{fd}, {}, value);
        CHECK(empty.ret() == -1);
        CHECK(empty.bsd_errno() == Again);

        const u64 one = 1;
        std::memcpy(memory, &one, sizeof(one));
        CHECK(call(24, std::array{fd}, value, {}).ret() == 8);

        // pollfd: fd, events, revents
        const std::array<u32, 2> pollfd{fd, PollIn};
        std::memcpy(memory + 0x100, pollfd.data(), sizeof(pollfd));
        const std::array pollfds{Buffer{Base + 0x100, sizeof(pollfd)}};
        const Reply polled = call(6, std::array{1u, 0u}, pollfds, pollfds);
        CHECK(polled.ret() == 1);
        u32 revents_word;
        std::memcpy(&revents_word, memory + 0x104, sizeof(revents_word));
        CHECK((revents_word >> 16) == PollIn);

        std::memset(memory, 0, 8);
        CHECK(call(25, std::array{fd}, {}, value).ret() == 8);
        u64 read_value;
        std::memcpy(&read_value, memory, sizeof(read_value));
        CHECK(read_value == 1);
        CHECK(call(25, std::array{fd}, {}, value).bsd_errno() == Again);
    }
}
