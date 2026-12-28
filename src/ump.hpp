// SPDX-FileCopyrightText: Ben Briedis
// SPDX-License-Identifier: Apache-2.0

#ifndef MIDI2SYNTH_UMP_HPP
#define MIDI2SYNTH_UMP_HPP

#include <cstdint>

// Reading Universal MIDI Packets (MIDI 2.0). A packet is one to four 32-bit words,
// in native byte order, its length fixed by the message type in the top four bits
// of its first word. Nothing here allocates: it is called from the audio thread.
namespace ump {

// Message types this synth acts on; the rest are skipped by length.
enum MessageType : uint8_t {
    kUtility      = 0x0,   // NOOP, jitter-reduction timestamps
    kMidi1Voice   = 0x2,   // MIDI 1.0 channel voice, carried in one word
    kMidi2Voice   = 0x4,   // MIDI 2.0 channel voice, two words
};

// MIDI 2.0 channel voice opcodes (the status nibble).
enum Opcode : uint8_t {
    kRegisteredPerNote = 0x0,
    kAssignablePerNote = 0x1,
    kRegisteredCtl     = 0x2,   // RPN, as one message
    kAssignableCtl     = 0x3,   // NRPN, as one message
    kRelRegisteredCtl  = 0x4,
    kRelAssignableCtl  = 0x5,
    kPerNoteBend       = 0x6,
    kNoteOff           = 0x8,
    kNoteOn            = 0x9,
    kPolyPressure      = 0xA,
    kControlChange     = 0xB,
    kProgramChange     = 0xC,
    kChannelPressure   = 0xD,
    kPitchBend         = 0xE,
    kPerNoteManagement = 0xF,
};

// Note On/Off attribute types. Pitch 7.9 is the exact pitch of the note, as a MIDI
// note number with 9 bits of fraction: 64.25 is 64 * 512 + 128.
enum Attribute : uint8_t {
    kAttrNone     = 0x0,
    kAttrPitch79  = 0x3,
};

// Words in a packet of each message type (UMP spec, table of message types).
inline int packetWords(uint32_t word0)
{
    static constexpr uint8_t words[16] = {1, 1, 1, 2, 2, 4, 1, 1, 2, 2, 2, 3, 3, 4, 4, 4};
    return words[word0 >> 28];
}

inline uint8_t messageType(uint32_t w0) { return uint8_t(w0 >> 28); }
inline uint8_t group(uint32_t w0)       { return uint8_t((w0 >> 24) & 0xF); }
inline uint8_t opcode(uint32_t w0)      { return uint8_t((w0 >> 20) & 0xF); }
inline uint8_t channel(uint32_t w0)     { return uint8_t((w0 >> 16) & 0xF); }
inline uint8_t byte2(uint32_t w0)       { return uint8_t((w0 >> 8) & 0x7F); }   // note / index
inline uint8_t byte3(uint32_t w0)       { return uint8_t(w0 & 0xFF); }          // attribute / bank

// Pitch 7.9 to a fractional MIDI note.
inline double pitch79ToNote(uint16_t p) { return p / 512.0; }

// A pitch bend's 32-bit value, centred on 0x80000000, as -1..+1.
inline double bend32ToUnit(uint32_t v)  { return (double(v) - 2147483648.0) / 2147483648.0; }

} // namespace ump

#endif
