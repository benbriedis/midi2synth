// SPDX-FileCopyrightText: Ben Briedis
// SPDX-License-Identifier: Apache-2.0

#ifndef MIDI2SYNTH_ALSA_UMP_INPUT_HPP
#define MIDI2SYNTH_ALSA_UMP_INPUT_HPP

#include <cstdint>
#include <functional>
#include <string>
#include <thread>

typedef struct _snd_seq snd_seq_t;

// A MIDI 2.0 input on the ALSA sequencer: a client that declares itself MIDI 2.0
// (UMP), with one writable port others can connect to. It is how programs without
// JACK UMP ports, or StageHand-style ALSA MIDI 2.0 senders, reach the synth.
//
// Senders that only speak MIDI 1.0 still work: the kernel converts their events to
// MIDI 2.0 packets for a MIDI 2.0 client.
//
// Its own thread blocks in poll() on the sequencer, and on a pipe that stop()
// writes to, so it wakes only for events or to quit. Each packet goes to onPacket
// on that thread, which is not real-time: the callback must hand it on to the audio
// thread without waiting.
class AlsaUmpInput {
public:
    using PacketFn = std::function<void(const uint32_t* words, int count)>;

    AlsaUmpInput() = default;
    ~AlsaUmpInput();
    AlsaUmpInput(const AlsaUmpInput&)            = delete;
    AlsaUmpInput& operator=(const AlsaUmpInput&) = delete;

    // Creates client `clientName` with port "in". On failure, `error` says why
    // (most often a kernel before 6.5 or an alsa-lib before 1.2.10).
    bool open(const std::string& clientName, std::string& error);
    // Subscribes a sender, given as "client:port" by name or number ("luvie:inst1",
    // "136:0").
    bool connectFrom(const std::string& source, std::string& error);
    // "client:port" of the input, for messages.
    std::string address() const;

    void start(PacketFn onPacket);
    void stop();

private:
    void run();

    snd_seq_t*  seq_    = nullptr;
    int         port_   = -1;
    int         quitPipe_[2] = {-1, -1};
    PacketFn    onPacket_;
    std::thread thread_;
};

#endif
