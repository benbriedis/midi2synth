# midi2synth

A small MIDI 2.0 synth for JACK, for testing MIDI 2.0 senders by ear. It takes
MIDI 2.0 from a JACK port (PipeWire's JACK) and from the ALSA sequencer.
It has no GUI. Each note is a square wave through a low-pass filter, voiced to
sound a little like a piano: bright when struck and mellowing as it rings,
dying away while held (high notes sooner), damped quickly when let go, and
quieter and duller when played softly. It plays at the note's exact pitch: a
Note On's Pitch 7.9 attribute when it has one, its note number otherwise. So
microtonal notes, such as those from Luvie's tuned harmony patterns, sound
where they are written.

## Build

Needs CMake, a C++17 compiler, the JACK development headers
(`libjack-jackd2-dev` on Debian and Ubuntu: only the headers are used at build
time, and PipeWire's libjack is the one picked up at run time), and the ALSA
development headers, alsa-lib 1.2.10 or later (`libasound2-dev`).

    cmake -S . -B build -G Ninja
    ninja -C build
    ctest --test-dir build

## Run

It runs as a JACK client, for its audio, and has two MIDI 2.0 inputs:

- **JACK** `midi2synth:in`: a `32 bit raw UMP` port, which needs PipeWire's
  JACK (pipewire-jack 1.4 or later); jack2 cannot make one. On a system where
  `libjack` is not PipeWire's, run it as `pw-jack ./build/midi2synth`.
- **ALSA** `midi2synth:in`: an ALSA sequencer MIDI 2.0 port, which needs
  Linux 6.5 or later. Senders that only speak MIDI 1.0 can connect too: the
  kernel converts what they send (and their notes play at the nearest
  semitone). `--no-alsa` leaves it out.

With either input, it runs. With jack2 it says the JACK input could not be
made and uses the ALSA one.

    ./build/midi2synth -c luvie:inst1     # from a JACK port
    ./build/midi2synth -s luvie:inst1     # from an ALSA port

`-c` connects a JACK MIDI 2.0 output, and `-s` an ALSA one. Either may be
repeated, or the connection made later in a patchbay (qpwgraph, Helvum and
Carla for JACK; `aconnect` for ALSA). The audio outputs go to the first two
system playback ports unless `--no-auto-connect` is given. Each note received
is printed:

    on   g1  ch1  key 38   D2-6¢       73.168 Hz  vel 0.79  (Pitch 7.9)
    off  g1  ch1  key 38

`-q` turns that off; `-n NAME` sets the JACK and ALSA client names, so several
can run.

ALSA events are played one JACK period after they arrive, which keeps their
timing steady. JACK ones play at their exact frame.

### With Luvie

In Luvie's outputs overlay, set the port's type to **Jack MIDI 2** and connect
it to the JACK input (`-c luvie:inst1`), or to **Native MIDI 2** and connect it
to the ALSA input (`-s luvie:inst1`). A MIDI 1.0 port reaches the synth too,
but what it sends is converted and loses the exact pitch, so tuned notes play
at the nearest semitone.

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
- `src/main.cpp`: the JACK client. It applies each event at its frame, merging
  in the ALSA input's packets, which arrive through a lock-free queue. Notes
  are handed to the main thread through another lock-free queue and a
  semaphore, then printed.
- `src/alsaUmpInput.*`: the ALSA sequencer MIDI 2.0 input. Its thread waits in
  `poll()`, and hands each packet on without blocking.
- `tests/synthTest.cpp`: drives the engine without JACK and measures the
  pitch it plays.

Not handled yet: per-note pitch bend and other per-note controllers, and
program changes.

## Licence

Apache License 2.0: see [LICENSE](LICENSE).
