// Packet transport between two game instances (docs/design_online.md, phase 2): whole messages
// {type, payload} to the one peer, in order. Loopback backend: TCP on 127.0.0.1 (the host listens, the other
// side connects). The Steam backend (phase 3) will sit behind the same calls.
#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

namespace net
{
struct Message
{
    uint8_t type = 0;
    std::vector<uint8_t> data;
};

bool Listen(uint16_t port);                         // host: accept one peer (blocks until it connects)
bool Connect(const char* address, uint16_t port);   // client: retries for ~30 s
bool Send(uint8_t type, const void* data, size_t size);
bool Poll(Message& out);                            // next received message, if any
bool Wait(Message& out, int timeoutMs);             // blocks until one arrives (false on timeout/close)
bool Connected();
void Close();
} // namespace net
