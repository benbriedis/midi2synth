// SPDX-FileCopyrightText: Ben Briedis
// SPDX-License-Identifier: Apache-2.0

#include "alsaUmpInput.hpp"
#include "ump.hpp"

#include <alsa/asoundlib.h>

#include <cerrno>
#include <poll.h>
#include <unistd.h>
#include <vector>

AlsaUmpInput::~AlsaUmpInput()
{
    stop();
    if (seq_) snd_seq_close(seq_);
    for (int fd : quitPipe_)
        if (fd >= 0) close(fd);
}

bool AlsaUmpInput::open(const std::string& clientName, std::string& error)
{
    if (int err = snd_seq_open(&seq_, "default", SND_SEQ_OPEN_INPUT, SND_SEQ_NONBLOCK); err < 0) {
        error = std::string("no ALSA sequencer: ") + snd_strerror(err);
        seq_  = nullptr;
        return false;
    }
    if (snd_seq_set_client_midi_version(seq_, SND_SEQ_CLIENT_UMP_MIDI_2_0) < 0) {
        error = "this ALSA has no MIDI 2.0 sequencer (needs Linux 6.5+ and alsa-lib 1.2.10+)";
        return false;
    }
    snd_seq_set_client_name(seq_, clientName.c_str());
    port_ = snd_seq_create_simple_port(
        seq_, "in", SND_SEQ_PORT_CAP_WRITE | SND_SEQ_PORT_CAP_SUBS_WRITE,
        SND_SEQ_PORT_TYPE_MIDI_GENERIC | SND_SEQ_PORT_TYPE_SYNTHESIZER |
            SND_SEQ_PORT_TYPE_APPLICATION);
    if (port_ < 0) {
        error = std::string("could not create the ALSA port: ") + snd_strerror(port_);
        return false;
    }
    if (pipe(quitPipe_) != 0) {
        error = "could not create a pipe";
        return false;
    }
    return true;
}

bool AlsaUmpInput::connectFrom(const std::string& source, std::string& error)
{
    snd_seq_addr_t addr;
    if (snd_seq_parse_address(seq_, &addr, source.c_str()) < 0) {
        error = "no ALSA port " + source;
        return false;
    }
    if (int err = snd_seq_connect_from(seq_, port_, addr.client, addr.port); err < 0) {
        error = "could not connect " + source + ": " + snd_strerror(err);
        return false;
    }
    return true;
}

std::string AlsaUmpInput::address() const
{
    return seq_ ? std::to_string(snd_seq_client_id(seq_)) + ":" + std::to_string(port_) : "";
}

void AlsaUmpInput::start(PacketFn onPacket)
{
    onPacket_ = std::move(onPacket);
    thread_   = std::thread([this] { run(); });
}

void AlsaUmpInput::stop()
{
    if (!thread_.joinable()) return;
    const char c = 1;
    if (write(quitPipe_[1], &c, 1) < 0) {}
    thread_.join();
}

void AlsaUmpInput::run()
{
    std::vector<pollfd> fds(size_t(snd_seq_poll_descriptors_count(seq_, POLLIN)) + 1);
    snd_seq_poll_descriptors(seq_, fds.data(), unsigned(fds.size() - 1), POLLIN);
    fds.back() = {quitPipe_[0], POLLIN, 0};

    for (;;) {
        if (poll(fds.data(), fds.size(), -1) < 0) {
            if (errno == EINTR) continue;
            return;
        }
        if (fds.back().revents) return;   // stop()
        // Everything queued (non-blocking, so this ends at -EAGAIN), then back to
        // poll().
        snd_seq_ump_event_t* ev = nullptr;
        while (snd_seq_ump_event_input(seq_, &ev) >= 0) {
            if (!ev || !snd_seq_ev_is_ump(ev)) continue;   // subscriptions and the like
            const int words = ump::packetWords(ev->ump[0]);
            onPacket_(ev->ump, words < 4 ? words : 4);
        }
    }
}
