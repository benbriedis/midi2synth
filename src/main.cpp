// SPDX-FileCopyrightText: Ben Briedis
// SPDX-License-Identifier: Apache-2.0

// midi2synth: a JACK client with one MIDI 2.0 (UMP) input and a stereo output,
// playing a square-wave voice per note at the note's exact pitch. For hearing what
// a MIDI 2.0 sender such as Luvie plays, microtonal notes included.
//
// Its input is a "32 bit raw UMP" port, which needs PipeWire's JACK
// (pipewire-jack 1.4 or later); jack2 has no such port type.

#include "synth.hpp"

#include <jack/jack.h>
#include <jack/midiport.h>

#include <atomic>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <semaphore.h>
#include <string>
#include <vector>

namespace {

constexpr const char* kUmpPortType = "32 bit raw UMP";

// Hands what the synth hears from the audio thread to the main thread, which
// prints it. Single producer, single consumer, fixed size: the audio thread only
// copies into a slot and posts a semaphore. When full, events are counted and
// dropped rather than waited for.
class EventLog : public SynthListener {
public:
    void onEvent(const SynthEvent& e) override {
        const unsigned head = head_.load(std::memory_order_relaxed);
        if (head - tail_.load(std::memory_order_acquire) >= kSize) { dropped_.fetch_add(1); return; }
        slots_[head % kSize] = e;
        head_.store(head + 1, std::memory_order_release);
        sem_post(&ready_);
    }
    // Main thread. Waits for events, or for wake() at shutdown.
    bool wait() { while (sem_wait(&ready_) != 0) {} return true; }
    void wake() { sem_post(&ready_); }
    template <class F> void drain(F f) {
        unsigned tail = tail_.load(std::memory_order_relaxed);
        while (tail != head_.load(std::memory_order_acquire)) {
            f(slots_[tail % kSize]);
            tail_.store(++tail, std::memory_order_release);
        }
    }
    unsigned takeDropped() { return dropped_.exchange(0); }
    EventLog()  { sem_init(&ready_, 0, 0); }
    ~EventLog() { sem_destroy(&ready_); }

private:
    static constexpr unsigned kSize = 1024;
    SynthEvent slots_[kSize];
    std::atomic<unsigned> head_{0}, tail_{0}, dropped_{0};
    sem_t ready_;
};

struct App {
    jack_client_t* client = nullptr;
    jack_port_t*   in     = nullptr;
    jack_port_t*   outL   = nullptr;
    jack_port_t*   outR   = nullptr;
    Synth*         synth  = nullptr;
};

App app;
EventLog eventLog;
std::atomic<bool> quit{false};

// The audio thread. Each event is applied at its own frame, so timing is exact.
int process(jack_nframes_t nframes, void*)
{
    void*  inBuf = jack_port_get_buffer(app.in, nframes);
    float* L     = static_cast<float*>(jack_port_get_buffer(app.outL, nframes));
    float* R     = static_cast<float*>(jack_port_get_buffer(app.outR, nframes));

    jack_nframes_t done = 0;
    const uint32_t count = jack_midi_get_event_count(inBuf);
    for (uint32_t i = 0; i < count; ++i) {
        jack_midi_event_t ev;
        if (jack_midi_event_get(&ev, inBuf, i) != 0) continue;
        const jack_nframes_t at = ev.time < nframes ? ev.time : nframes - 1;
        if (at > done) { app.synth->render(L + done, R + done, int(at - done)); done = at; }
        // A UMP event is whole 32-bit words in native byte order. Copied out, as
        // the event's bytes carry no alignment promise.
        uint32_t words[16];
        const int n = int(ev.size / 4) < 16 ? int(ev.size / 4) : 16;
        std::memcpy(words, ev.buffer, size_t(n) * 4);
        app.synth->handleUmp(words, n);
    }
    if (done < nframes) app.synth->render(L + done, R + done, int(nframes - done));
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
    eventLog.wake();   // sem_post is async-signal-safe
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
        "A MIDI 2.0 square-wave synth for JACK (PipeWire). Plays each note at its\n"
        "exact pitch, from the Note On's Pitch 7.9 attribute when it has one.\n"
        "\n"
        "  -n, --name NAME       JACK client name (default midi2synth)\n"
        "  -c, --connect PORT    connect PORT to the MIDI 2.0 input; may be repeated\n"
        "                        (e.g. -c luvie:inst1 for a Luvie \"Jack MIDI 2\" port)\n"
        "      --no-auto-connect leave the audio outputs unconnected\n"
        "  -q, --quiet           don't print the notes received\n"
        "  -h, --help            this text\n",
        exe);
}

} // namespace

int main(int argc, char** argv)
{
    std::string name = "midi2synth";
    std::vector<std::string> sources;
    bool autoConnect = true, quiet = false;

    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&]() -> const char* {
            if (i + 1 >= argc) { std::fprintf(stderr, "%s needs a value\n", a.c_str()); std::exit(2); }
            return argv[++i];
        };
        if (a == "-n" || a == "--name")           name = next();
        else if (a == "-c" || a == "--connect")   sources.push_back(next());
        else if (a == "--no-auto-connect")        autoConnect = false;
        else if (a == "-q" || a == "--quiet")     quiet = true;
        else if (a == "-h" || a == "--help")      { usage(argv[0]); return 0; }
        else { std::fprintf(stderr, "unknown option %s\n\n", a.c_str()); usage(argv[0]); return 2; }
    }

    jack_status_t status;
    app.client = jack_client_open(name.c_str(), JackNoStartServer, &status);
    if (!app.client) {
        std::fprintf(stderr, "Could not connect to JACK (is PipeWire running?)\n");
        return 1;
    }
    app.in = jack_port_register(app.client, "in", kUmpPortType, JackPortIsInput, 0);
    if (!app.in) {
        std::fprintf(stderr, "Could not create a MIDI 2.0 (\"%s\") port. That needs PipeWire's "
                             "JACK (pipewire-jack 1.4+); jack2 cannot make one.\n", kUmpPortType);
        jack_client_close(app.client);
        return 1;
    }
    app.outL = jack_port_register(app.client, "out_L", JACK_DEFAULT_AUDIO_TYPE, JackPortIsOutput, 0);
    app.outR = jack_port_register(app.client, "out_R", JACK_DEFAULT_AUDIO_TYPE, JackPortIsOutput, 0);

    Synth synth(jack_get_sample_rate(app.client));
    if (!quiet) synth.setListener(&eventLog);
    app.synth = &synth;

    jack_set_process_callback(app.client, process, nullptr);
    jack_on_shutdown(app.client, onShutdown, nullptr);
    std::signal(SIGINT, onSignal);
    std::signal(SIGTERM, onSignal);

    if (jack_activate(app.client) != 0) {
        std::fprintf(stderr, "Could not activate the JACK client\n");
        jack_client_close(app.client);
        return 1;
    }

    const std::string inName = name + ":in";
    for (const auto& src : sources)
        if (jack_connect(app.client, src.c_str(), jack_port_name(app.in)) != 0)
            std::fprintf(stderr, "Could not connect %s -> %s\n", src.c_str(), inName.c_str());
    if (autoConnect) {
        if (const char** play = jack_get_ports(app.client, nullptr, JACK_DEFAULT_AUDIO_TYPE,
                                               JackPortIsPhysical | JackPortIsInput)) {
            if (play[0]) jack_connect(app.client, jack_port_name(app.outL), play[0]);
            if (play[0]) jack_connect(app.client, jack_port_name(app.outR), play[1] ? play[1] : play[0]);
            jack_free(play);
        }
    }

    std::printf("%s ready at %u Hz: MIDI 2.0 in on %s. Ctrl+C to quit.\n",
                name.c_str(), jack_get_sample_rate(app.client), inName.c_str());
    std::fflush(stdout);

    // Woken by each event the synth reports, and by Ctrl+C or JACK going away.
    while (!quit) {
        eventLog.wait();
        eventLog.drain(print);
        if (unsigned d = eventLog.takeDropped()) std::printf("(%u events not shown)\n", d);
        std::fflush(stdout);
    }

    jack_deactivate(app.client);
    jack_client_close(app.client);
    return 0;
}
