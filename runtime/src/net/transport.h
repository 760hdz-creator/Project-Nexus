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
    uint8_t from = 0; // peer it came from (host: joiner order; others: 0 = the host)
    std::vector<uint8_t> data;
};

// idle (optional) runs about every 16 ms while waiting (the game presents a frame there; window stays alive).
bool Listen(uint16_t port, void (*idle)() = nullptr, int count = 1);        // host: accept `count` peers (blocks)
bool Connect(const char* address, uint16_t port, void (*idle)() = nullptr); // client: retries (~30 s, 300 s with idle)
void AbortWait();                                   // from idle: Listen/Connect give up (return false)
bool Send(uint8_t type, const void* data, size_t size);             // to every peer
bool SendTo(int peer, uint8_t type, const void* data, size_t size); // to one peer
int PeerCount();
bool Poll(Message& out);                            // next received message, if any
bool Wait(Message& out, int timeoutMs);             // blocks until one arrives (false on timeout/close)
bool Connected();
void Close();

// Host side of spectating: a second listen port, any number of spectators. Never blocks the game thread:
// each spectator has its own send queue and writer thread; a dead one is dropped.
void SpecServe(uint16_t port);                       // start accepting (idempotent)
bool SpecPoll(int& id, Message& out);                // next event: type 0 = spectator `id` connected, else its message
void SpecSend(int id, uint8_t type, const void* data, size_t size); // queued; no-op for a dropped spectator
void SpecSendAll(uint8_t type, const void* data, size_t size);      // to every connected spectator
void SpecDrop(int id);
} // namespace net
