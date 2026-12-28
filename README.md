# midi2synth

A small MIDI 2.0 synth for JACK on PipeWire, for testing MIDI 2.0 senders by ear.
It has no GUI. Each note is a square wave through a low-pass filter, voiced to
sound a little like a piano: bright when struck and mellowing as it rings,
dying away while held (high notes sooner), damped quickly when let go, and
quieter and duller when played softly. It plays at the note's exact pitch: a
Note On's Pitch 7.9 attribute when it has one, its note number otherwise. So
microtonal notes, such as those from Luvie's tuned harmony patterns, sound
where they are written.

## Build

Needs CMake, a C++17 compiler and the JACK development headers
(`libjack-jackd2-dev` on Debian and Ubuntu: only the headers are used at build
time, and PipeWire's libjack is the one picked up at run time).

    cmake -S . -B build -G Ninja
    ninja -C build
    ctest --test-dir build

## Run

It needs PipeWire's JACK (pipewire-jack 1.4 or later): its input is a
`32 bit raw UMP` port, which jack2 cannot make. On a system where `libjack`
is not PipeWire's, run it as `pw-jack ./build/midi2synth`.

    ./build/midi2synth -c luvie:inst1

`-c` connects a MIDI 2.0 output to the synth's input. It may be repeated, or
the connection made later in any patchbay (qpwgraph, Helvum, Carla). The
audio outputs go to the first two system playback ports unless
`--no-auto-connect` is given. Each note received is printed:

    on   g1  ch1  key 38   D2-6¢       73.168 Hz  vel 0.79  (Pitch 7.9)
    off  g1  ch1  key 38

`-q` turns that off; `-n NAME` sets the JACK client name, so several can run.

### With Luvie

In Luvie's outputs overlay, set the port's type to **Jack MIDI 2**, then
connect that port to `midi2synth:in`. A MIDI 1.0 port reaches the synth too,
but PipeWire converts what it sends and drops the exact pitch, so tuned notes
play at the nearest semitone.

## What it understands

- MIDI 2.0 channel voice messages (UMP message type 4):
  - Note On and Note Off, with the Pitch 7.9 attribute
  - pitch bend
  - Pitch Bend Sensitivity (RPN 0), default ±2 semitones
  - All Sound Off (CC 120) and All Notes Off (CC 123)
- The same, as MIDI 1.0 messages carried in UMP (message type 2).
- Everything else is skipped.

Notes are matched by group, channel and note number. A second Note On on a
sounding key restarts that note, so two notes at different pitches must use
different keys, as Luvie does on a MIDI 2.0 port. There are 32 voices; past
that the oldest note is taken.

## Layout

- `src/synth.*`: the sound engine, with no JACK in it, real-time safe (no
  allocation, locks or system calls).
- `src/ump.hpp`: reading UMP packets.
- `src/main.cpp`: the JACK client. It applies each event at its frame. Notes
  are handed to the main thread through a lock-free queue and a semaphore,
  then printed.
- `tests/synthTest.cpp`: drives the engine without JACK and measures the
  pitch it plays.

Not handled yet: per-note pitch bend and other per-note controllers, program
changes, and MIDI 2.0 input through the ALSA sequencer.

## Licence

Apache License 2.0: see [LICENSE](LICENSE).
