// SPDX-FileCopyrightText: Ben Briedis
// SPDX-License-Identifier: Apache-2.0

#ifndef MIDI2SYNTH_SYNTH_HPP
#define MIDI2SYNTH_SYNTH_HPP

#include <array>
#include <cstdint>

// What the synth heard, for whoever wants to show it. Filled on the audio thread,
// so a listener must not block or allocate (see EventLog in main.cpp).
struct SynthEvent {
    enum class Kind : uint8_t { NoteOn, NoteOff, PitchBend, BendRange, AllOff, Stolen };
    Kind     kind;
    uint8_t  group;
    uint8_t  channel;
    uint8_t  key;        // the note number the message carried
    double   pitch;      // NoteOn: the fractional MIDI note played; BendRange: semitones
    double   value;      // NoteOn: velocity 0..1; PitchBend: -1..+1
    bool     exact;      // NoteOn: the pitch came from a Pitch 7.9 attribute
};

struct SynthListener {
    virtual void onEvent(const SynthEvent& e) = 0;
    virtual ~SynthListener() = default;
};

// A polyphonic synth driven by UMP, voiced to sound a little like a piano: a
// square wave through a low-pass filter that is bright when the note is struck
// and mellows as it rings, with a level that dies away while the key is held
// (sooner for high notes) and is damped quickly when it is let go.
//
// Every note has its own pitch, taken from the Note On's Pitch 7.9 attribute when
// it has one, so microtonal notes sound where they are written. Notes are matched by group, channel and
// note number, so a Note Off ends the note its Note On began.
//
// Real-time safe: no allocation, no locks, no system calls. Everything is sized
// up front.
class Synth {
public:
    static constexpr int kVoices = 32;

    explicit Synth(double sampleRate);

    void setListener(SynthListener* l) { listener_ = l; }

    // Every packet in `words` (several may follow each other), in order.
    void handleUmp(const uint32_t* words, int count);

    // Write the next n samples to left and right (overwriting them).
    void render(float* left, float* right, int n);

    // Silence everything at once (All Sound Off).
    void allSoundOff();

    int activeVoices() const;

private:
    struct Voice {
        bool     active   = false;
        bool     released = false;
        uint8_t  group = 0, channel = 0, key = 0;
        double   pitch    = 69.0;   // fractional MIDI note, before channel bend
        double   phase    = 0.0;
        bool     attacking = true;
        double   level    = 0.0;    // envelope, 0..1
        double   decayMul = 1.0;    // level's per-sample fall while held
        double   bright   = 0.0;    // filter brightness, falling from the strike
        double   velocity = 0.0;    // 0..1
        double   gain     = 0.0;    // from velocity
        double   lp1 = 0.0, lp2 = 0.0;   // the filter's state (two integrators)
        uint64_t started  = 0;      // for stealing the oldest
    };
    struct Channel {
        double bend      = 0.0;     // -1..+1
        double bendRange = 2.0;     // semitones (RPN 0)
        // A MIDI 1.0 RPN arrives as CC 101/100 then 6/38; MIDI 2.0 sends it whole.
        uint8_t rpnMsb = 0x7F, rpnLsb = 0x7F;
    };

    void handleMidi2(uint32_t w0, uint32_t w1);
    void handleMidi1(uint32_t w0);
    void noteOn(uint8_t grp, uint8_t ch, uint8_t key, double pitch, double vel, bool exact);
    void noteOff(uint8_t grp, uint8_t ch, uint8_t key);
    void allNotesOff(uint8_t grp, uint8_t ch);
    void setBend(uint8_t grp, uint8_t ch, double unit);
    void setBendRange(uint8_t grp, uint8_t ch, double semitones);
    void emit(const SynthEvent& e) { if (listener_) listener_->onEvent(e); }
    Channel& chan(uint8_t grp, uint8_t ch) { return channels_[(grp & 0xF) * 16 + (ch & 0xF)]; }

    double sampleRate_;
    double attackStep_, releaseMul_, brightMul_;
    uint64_t counter_ = 0;
    std::array<Voice, kVoices> voices_{};
    std::array<Channel, 16 * 16> channels_{};
    SynthListener* listener_ = nullptr;
};

#endif
