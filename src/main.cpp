// SPDX-FileCopyrightText: Ben Briedis
// SPDX-License-Identifier: Apache-2.0

// midi2synth: a JACK client with a stereo output, playing a voice per note at the
// note's exact pitch. For hearing what a MIDI 2.0 sender such as Luvie plays,
// microtonal notes included.
//
// It takes MIDI 2.0 (UMP) from two places, either or both:
//   - a JACK "32 bit raw UMP" input port, which needs PipeWire's JACK
//     (pipewire-jack 1.4 or later); jack2 has no such port type.
//   - an ALSA sequencer MIDI 2.0 port (Linux 6.5+, alsa-lib 1.2.10+), for senders
//     outside JACK, e.g. a Luvie "Native MIDI 2" port.
//
// Under a Non Session Manager (RaySession and others) it takes its client name from
// the session and leaves its audio unconnected, for the session to connect.

#include "alsaUmpInput.hpp"
#include "nsmClient.hpp"
#include "synth.hpp"

#include <jack/jack.h>
#include <jack/midiport.h>

#include <atomic>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cerrno>
#include <poll.h>
#include <string>
#include <sys/eventfd.h>
#include <unistd.h>
#include <vector>

namespace {

constexpr const char* kUmpPortType = "32 bit raw UMP";

// Hands what the synth hears from the audio thread to the main thread, which
// prints it. Single producer, single consumer, fixed size: the audio thread only
// copies into a slot and writes an eventfd, which never blocks. When full, events
// are counted and dropped rather than waited for. The main thread polls fd(), along
// with the session manager's socket.
class EventLog : public SynthListener {
public:
    void onEvent(const SynthEvent& e) override {
        const unsigned head = head_.load(std::memory_order_relaxed);
        if (head - tail_.load(std::memory_order_acquire) >= kSize) { dropped_.fetch_add(1); return; }
        slots_[head % kSize] = e;
        head_.store(head + 1, std::memory_order_release);
        wake();
    }
    int  fd() const { return fd_; }
    // Also for signals and JACK going away: write() is async-signal-safe.
    void wake() { const uint64_t one = 1; if (write(fd_, &one, sizeof one) < 0) {} }
    void clearWake() { uint64_t n; if (read(fd_, &n, sizeof n) < 0) {} }
    template <class F> void drain(F f) {
        unsigned tail = tail_.load(std::memory_order_relaxed);
        while (tail != head_.load(std::memory_order_acquire)) {
            f(slots_[tail % kSize]);
            tail_.store(++tail, std::memory_order_release);
        }
    }
    unsigned takeDropped() { return dropped_.exchange(0); }
    EventLog()  { fd_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC); }
    ~EventLog() { close(fd_); }

private:
    static constexpr unsigned kSize = 1024;
    SynthEvent slots_[kSize];
    std::atomic<unsigned> head_{0}, tail_{0}, dropped_{0};
    int fd_ = -1;
};

// Packets from the ALSA input, on their way to the audio thread. Single producer
// (the ALSA thread), single consumer (process()), fixed size. Each is stamped with
// JACK's frame clock on arrival, so process() can play it a fixed period later
// rather than at whatever cycle it happened to land in.
class PacketQueue {
public:
    struct Packet { uint32_t w[4]; int n; jack_nframes_t stamp; };

    bool push(const uint32_t* words, int n, jack_nframes_t stamp) {
        const unsigned head = head_.load(std::memory_order_relaxed);
        if (head - tail_.load(std::memory_order_acquire) >= kSize) return false;
        Packet& p = slots_[head % kSize];
        std::memcpy(p.w, words, size_t(n) * 4);
        p.n = n;
        p.stamp = stamp;
        head_.store(head + 1, std::memory_order_release);
        return true;
    }
    const Packet* peek() const {
        const unsigned tail = tail_.load(std::memory_order_relaxed);
        return tail == head_.load(std::memory_order_acquire) ? nullptr : &slots_[tail % kSize];
    }
    void pop() { tail_.store(tail_.load(std::memory_order_relaxed) + 1, std::memory_order_release); }

private:
    static constexpr unsigned kSize = 4096;
    Packet slots_[kSize];
    std::atomic<unsigned> head_{0}, tail_{0};
};

struct App {
    jack_client_t* client = nullptr;
    jack_port_t*   in     = nullptr;
    jack_port_t*   outL   = nullptr;
    jack_port_t*   outR   = nullptr;
    Synth*         synth  = nullptr;
};

App app;
PacketQueue alsaPackets;
std::atomic<unsigned> alsaDropped{0};
EventLog eventLog;
std::atomic<bool> quit{false};

// The audio thread. JACK events are applied at their own frame, so their timing is
// exact. ALSA ones are played one period after they arrived, which keeps their
// timing steady (a fixed latency, no jitter from where in a cycle they landed).
// The two streams are merged in time order.
int process(jack_nframes_t nframes, void*)
{
    void*  inBuf = app.in ? jack_port_get_buffer(app.in, nframes) : nullptr;
    float* L     = static_cast<float*>(jack_port_get_buffer(app.outL, nframes));
    float* R     = static_cast<float*>(jack_port_get_buffer(app.outR, nframes));
    const jack_nframes_t cycleStart = jack_last_frame_time(app.client);

    // An ALSA packet's frame within this cycle, or nframes if it belongs to a later one.
    auto alsaFrame = [&](const PacketQueue::Packet& p) -> jack_nframes_t {
        const int32_t off = int32_t(p.stamp + nframes - cycleStart);
        if (off < 0) return 0;
        return off < int32_t(nframes) ? jack_nframes_t(off) : nframes;
    };

    jack_nframes_t done = 0;
    auto renderTo = [&](jack_nframes_t at) {
        if (at > done) { app.synth->render(L + done, R + done, int(at - done)); done = at; }
    };

    const uint32_t count = inBuf ? jack_midi_get_event_count(inBuf) : 0;
    uint32_t i = 0;
    jack_midi_event_t ev{};
    bool haveJack = false;
    for (;;) {
        if (!haveJack && i < count) haveJack = jack_midi_event_get(&ev, inBuf, i++) == 0;
        const PacketQueue::Packet* p = alsaPackets.peek();
        const jack_nframes_t pAt = p ? alsaFrame(*p) : nframes;
        const jack_nframes_t jAt = haveJack ? (ev.time < nframes ? ev.time : nframes - 1) : nframes;
        if (pAt >= nframes && !haveJack) break;
        if (haveJack && jAt <= pAt) {
            renderTo(jAt);
            // A UMP event is whole 32-bit words in native byte order. Copied out, as
            // the event's bytes carry no alignment promise.
            uint32_t words[16];
            const int n = int(ev.size / 4) < 16 ? int(ev.size / 4) : 16;
            std::memcpy(words, ev.buffer, size_t(n) * 4);
            app.synth->handleUmp(words, n);
            haveJack = false;
        } else {
            renderTo(pAt);
            app.synth->handleUmp(p->w, p->n);
            alsaPackets.pop();
        }
    }
    renderTo(nframes);
    return 0;
}

void onShutdown(void*)
{
    quit = true;
    eventLog.wake();
}

void onSignal(int)
{
    quit = true;
    eventLog.wake();
}

const char* noteName(double pitch, char* buf, size_t len)
{
    static const char* names[12] = {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};
    const int nearest = int(std::lround(pitch));
    const int cents   = int(std::lround((pitch - nearest) * 100.0));
    const int pc      = ((nearest % 12) + 12) % 12;
    if (cents == 0) std::snprintf(buf, len, "%s%d", names[pc], nearest / 12 - 1);
    else std::snprintf(buf, len, "%s%d%+d\xc2\xa2", names[pc], nearest / 12 - 1, cents);
    return buf;
}

void print(const SynthEvent& e)
{
    char name[32];
    switch (e.kind) {
    case SynthEvent::Kind::NoteOn:
        std::printf("on   g%-2d ch%-2d key %-3d  %-10s %8.3f Hz  vel %.2f%s\n",
                    e.group + 1, e.channel + 1, e.key, noteName(e.pitch, name, sizeof name),
                    440.0 * std::exp2((e.pitch - 69.0) / 12.0), e.value,
                    e.exact ? "  (Pitch 7.9)" : "");
        break;
    case SynthEvent::Kind::NoteOff:
        std::printf("off  g%-2d ch%-2d key %-3d\n", e.group + 1, e.channel + 1, e.key);
        break;
    case SynthEvent::Kind::PitchBend:
        std::printf("bend g%-2d ch%-2d %+.4f\n", e.group + 1, e.channel + 1, e.value);
        break;
    case SynthEvent::Kind::BendRange:
        std::printf("bend range g%-2d ch%-2d %.2f semitones\n", e.group + 1, e.channel + 1, e.pitch);
        break;
    case SynthEvent::Kind::AllOff:
        if (e.group == 0xFF) std::printf("all sound off\n");
        else std::printf("all notes off g%-2d ch%-2d\n", e.group + 1, e.channel + 1);
        break;
    case SynthEvent::Kind::Stolen:
        std::printf("voice stolen from key %d (out of voices)\n", e.key);
        break;
    }
}

void usage(const char* exe)
{
    std::printf(
        "Usage: %s [options]\n"
        "\n"
        "A MIDI 2.0 synth for JACK. Plays each note at its exact pitch, from the\n"
        "Note On's Pitch 7.9 attribute when it has one. Takes MIDI 2.0 from a JACK\n"
        "UMP port (PipeWire's JACK), or an ALSA sequencer MIDI 2.0 port, or both.\n"
        "\n"
        "  -n, --name NAME       client name (default midi2synth); the ALSA client\n"
        "                        adds \" (Native)\"\n"
        "  -p, --ports WHICH     the MIDI input: jack (default), native (ALSA) or both.\n"
        "                        PipeWire shows ALSA ports in the JACK graph too, so\n"
        "                        both lists the input twice\n"
        "  -c, --connect PORT    connect JACK port PORT to the JACK input; may be\n"
        "                        repeated (e.g. -c luvie:inst1, a Luvie \"Jack MIDI 2\" port)\n"
        "  -s, --alsa-connect P  connect ALSA port P to the ALSA input; may be repeated\n"
        "                        (e.g. -s luvie:inst1, a Luvie \"Native MIDI 2\" port)\n"
        "      --no-auto-connect leave the audio outputs unconnected\n"
        "  -q, --quiet           don't print the notes received\n"
        "  -h, --help            this text\n"
        "\n"
        "Under a Non Session Manager (e.g. RaySession) the client name comes from the\n"
        "session, and the audio outputs are left for the session to connect.\n",
        exe);
}


struct Options {
    std::string name = "midi2synth";
    std::vector<std::string> sources, alsaSources;
    bool autoConnect = true, quiet = false;
    bool jackIn = true, alsaIn = false;   // --ports
};

AlsaUmpInput alsa;
bool         alsaOk  = false;
bool         running = false;
Synth*       synth   = nullptr;

// Opens the clients and starts playing. "" on success, or what went wrong.
std::string startEngine(const std::string& name, const Options& o)
{
    jack_status_t status;
    app.client = jack_client_open(name.c_str(), JackNoStartServer, &status);
    if (!app.client) return "could not connect to JACK (is PipeWire running?)";
    // The ALSA client is named for its system, so that in a JACK patchbay, where
    // PipeWire's MIDI bridge shows it too, it is clear which block is which.
    if (o.alsaIn) {
        std::string err;
        alsaOk = alsa.open(name + " (Native)", err);
        if (!alsaOk) std::fprintf(stderr, "No ALSA MIDI 2.0 input: %s\n", err.c_str());
        for (const auto& src : o.alsaSources)
            if (alsaOk && !alsa.connectFrom(src, err)) std::fprintf(stderr, "%s\n", err.c_str());
    } else if (!o.alsaSources.empty())
        std::fprintf(stderr, "ALSA connections ignored: no ALSA input (see --ports)\n");

    if (o.jackIn) {
        app.in = jack_port_register(app.client, "in", kUmpPortType, JackPortIsInput, 0);
        if (!app.in)
            std::fprintf(stderr, "Could not create a JACK MIDI 2.0 (\"%s\") port. That needs "
                                 "PipeWire's JACK (pipewire-jack 1.4+); jack2 cannot make one. "
                                 "--ports native takes MIDI from ALSA instead.\n", kUmpPortType);
    }
    if (!app.in && !alsaOk) return "no MIDI 2.0 input could be made";
    app.outL = jack_port_register(app.client, "out_L", JACK_DEFAULT_AUDIO_TYPE, JackPortIsOutput, 0);
    app.outR = jack_port_register(app.client, "out_R", JACK_DEFAULT_AUDIO_TYPE, JackPortIsOutput, 0);

    synth = new Synth(jack_get_sample_rate(app.client));
    if (!o.quiet) synth->setListener(&eventLog);
    app.synth = synth;

    if (alsaOk)
        alsa.start([](const uint32_t* words, int n) {
            if (!alsaPackets.push(words, n, jack_frame_time(app.client))) alsaDropped.fetch_add(1);
        });

    jack_set_process_callback(app.client, process, nullptr);
    jack_on_shutdown(app.client, onShutdown, nullptr);
    if (jack_activate(app.client) != 0) return "could not activate the JACK client";
    running = true;

    const std::string inName = std::string(jack_get_client_name(app.client)) + ":in";
    for (const auto& src : o.sources)
        if (!app.in || jack_connect(app.client, src.c_str(), jack_port_name(app.in)) != 0)
            std::fprintf(stderr, "Could not connect %s -> %s\n", src.c_str(), inName.c_str());
    if (o.autoConnect) {
        if (const char** play = jack_get_ports(app.client, nullptr, JACK_DEFAULT_AUDIO_TYPE,
                                               JackPortIsPhysical | JackPortIsInput)) {
            if (play[0]) jack_connect(app.client, jack_port_name(app.outL), play[0]);
            if (play[0]) jack_connect(app.client, jack_port_name(app.outR), play[1] ? play[1] : play[0]);
            jack_free(play);
        }
    }

    std::printf("%s ready at %u Hz. MIDI 2.0 in on", name.c_str(), jack_get_sample_rate(app.client));
    if (app.in) std::printf(" JACK %s", inName.c_str());
    if (app.in && alsaOk) std::printf(" and");
    if (alsaOk) std::printf(" ALSA \"%s (Native)\":in (%s)", name.c_str(), alsa.address().c_str());
    std::printf(".\n");
    std::fflush(stdout);
    return "";
}

} // namespace

int main(int argc, char** argv)
{
    Options o;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&]() -> const char* {
            if (i + 1 >= argc) { std::fprintf(stderr, "%s needs a value\n", a.c_str()); std::exit(2); }
            return argv[++i];
        };
        if (a == "-n" || a == "--name")           o.name = next();
        else if (a == "-c" || a == "--connect")   o.sources.push_back(next());
        else if (a == "-s" || a == "--alsa-connect") o.alsaSources.push_back(next());
        else if (a == "-p" || a == "--ports") {
            const std::string v = next();
            if (v == "jack")        { o.jackIn = true;  o.alsaIn = false; }
            else if (v == "native") { o.jackIn = false; o.alsaIn = true; }
            else if (v == "both")   { o.jackIn = true;  o.alsaIn = true; }
            else { std::fprintf(stderr, "--ports takes jack, native or both\n"); return 2; }
        }
        else if (a == "--no-auto-connect")        o.autoConnect = false;
        else if (a == "-q" || a == "--quiet")     o.quiet = true;
        else if (a == "-h" || a == "--help")      { usage(argv[0]); return 0; }
        else { std::fprintf(stderr, "unknown option %s\n\n", a.c_str()); usage(argv[0]); return 2; }
    }
    std::signal(SIGINT, onSignal);
    std::signal(SIGTERM, onSignal);   // how a session manager ends its clients

    // Under a session manager, nothing starts until it opens the session: the
    // client name is the session's, and the session restores the connections.
    NsmClient nsm;
    const char* slash = std::strrchr(argv[0], '/');
    const bool underNsm = nsm.announce(
        "midi2synth", slash ? slash + 1 : argv[0],
        [&](const std::string&, const std::string& clientId) -> std::string {
            if (running) return "already open";
            Options so = o;
            so.autoConnect = false;
            return startEngine(clientId, so);
        },
        [] { return std::string(); });   // nothing to save

    if (!underNsm) {
        const std::string err = startEngine(o.name, o);
        if (!err.empty()) {
            std::fprintf(stderr, "%s\n", err.c_str());
            if (app.client) jack_client_close(app.client);
            return 1;
        }
        std::printf("Ctrl+C to quit.\n");
        std::fflush(stdout);
    }

    // Woken by each event the synth reports, by Ctrl+C or JACK going away, and
    // (under NSM) by session messages.
    pollfd fds[2] = {{eventLog.fd(), POLLIN, 0}, {nsm.fd(), POLLIN, 0}};
    const nfds_t nfds = underNsm ? 2 : 1;
    while (!quit) {
        if (poll(fds, nfds, -1) < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (underNsm && fds[1].revents) nsm.handle();
        if (fds[0].revents) {
            eventLog.clearWake();
            eventLog.drain(print);
            if (unsigned d = eventLog.takeDropped()) std::printf("(%u events not shown)\n", d);
            if (unsigned d = alsaDropped.exchange(0)) std::printf("(%u ALSA packets dropped: queue full)\n", d);
            std::fflush(stdout);
        }
    }

    alsa.stop();
    if (running) jack_deactivate(app.client);
    if (app.client) jack_client_close(app.client);
    delete synth;
    return 0;
}
