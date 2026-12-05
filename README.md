# AutoShift

Pitch correction for the [1010music bento](https://1010music.com). Put it on a
track as a Track FX and it pulls the voice onto the notes of a key and scale,
from a gentle fix of notes that drift out of tune to the hard, robotic snap.

**Download:** get `AutoShift-1.1.0.zip` from the
[latest release](https://github.com/lukeco11/bento-autoshift/releases/latest).
It holds the card folder, ready to copy, so you don't need to build anything.

## What you need

- A bento running firmware **1.7.0 or later** (the first with plugin support)
- One voice at a time: a lead vocal, a whistle, a mono synth line. Chords and
  harmonies will confuse it.

## Install

1. Download `AutoShift-1.1.0.zip` from the
   [latest release](https://github.com/lukeco11/bento-autoshift/releases/latest)
   and unzip it, or build `plugin.elf` yourself (see [Building](#building)).
2. Copy the `autoshift` folder (holding `plugin.elf`) into the `Plugins` folder
   at the top of bento's microSD card, so you have `/Plugins/autoshift/plugin.elf`.
   Don't replace the whole `Plugins` folder: it holds your other plugins.
3. On bento, open the **Mixer**, select your track and tap **Track FX**. If the
   track already has an effect, tap **Change FX**. Pick **AutoShift** (it's in the
   "Other" category) and tap **Load**.

AutoShift is a Track FX only. It doesn't appear as a DJ FX on the X/Y pads.

## Knobs

| Knob | What it does |
|---|---|
| **Key** | C to B. Set it to your song's key: plugins can't read the project's key. |
| **Scale** | Chromatic, Major, Minor, Harm Minor, Mel Minor, Dorian, Phrygian, Lydian, Mixolydian, Locrian, Maj Penta, Min Penta, Blues, or **Track Notes** |
| **Retune** | How fast the voice is pulled onto the note. 1 ms is the hard robotic snap. Around 20 ms (the default) is tight but natural. 100–300 ms only fixes notes that stay out of tune, and keeps vibrato and slides. |
| **Amount** | How much of the correction to apply. |

**Track Notes** ignores Key and uses the notes the track itself plays (its
sequence, pads or MIDI) as the scale. Play a note and the voice snaps to it.
Play a chord and the voice snaps to the nearest chord note. The notes stay until
you play the next ones.

## Tips

- **Recording a USB mic** through bento's USB Host port: set the recording input
  to **USBH L** (mono).
- **To hear yourself corrected while you sing**, set up an External track with
  Knob 6 (Input) on your input, and put AutoShift on that track.
- **Reverb:** on one-shot and loop tracks, per-pad sends skip Track FX, so the
  uncorrected voice can reach the reverb. Use the Mixer's sends instead.
- The delay through AutoShift is about 8 ms.

## How it works

1. **Listen.** A low-passed, down-sampled copy of the audio (about 8 kHz) is
   searched for its repeating period with the YIN method, every 8 ms. That gives
   the note being sung, and whether it's a note at all: an "s" or a breath has
   no pitch and is left alone. The search runs in the plugin's fast state memory.
2. **Decide.** The target is the nearest note in the key and scale to where the
   voice is centred, with vibrato averaged out. Retune sets how quickly the
   correction follows. The pitch's movement is predicted a few milliseconds
   ahead, so the correction keeps up with vibrato and slides.
3. **Shift.** The voice is cut into short overlapping slices, one pitch period
   apart (PSOLA). Played back closer together the pitch goes up; further apart,
   it goes down. The speed and the character of the voice stay the same.

## Building

AutoShift is built with the 1010music Plugin SDK 1.0, which 1010music shares
on the bento plugins channel of their Discord. You also need Python 3 and the
[Arm GNU Toolchain](https://developer.arm.com/downloads/-/arm-gnu-toolchain-downloads)
(`arm-none-eabi`). The SDK's developer guide covers setup.

Clone this repo into the SDK folder as `autoshift`, then build:

```
cd bento-plugin-sdk-1.0.0
git clone https://github.com/lukeco11/bento-autoshift.git autoshift
python tools/mpsdk.py test autoshift      # desktop checks
python tools/mpsdk.py build autoshift     # build/Plugins/autoshift/plugin.elf
```

To hear it without the device, process a 48 kHz WAV file:

```
python tools/mpsdk.py render autoshift in.wav out.wav 0 0.0769 0.43 1
```

The numbers are the knobs in order, from 0 to 1: Key (0 = C), Scale
(0.0769 = Major), Retune (0 = 1 ms, 0.43 = 20 ms, 1 = 1000 ms) and Amount.

## Limits

| | |
|---|---|
| Pitch range | About 70 Hz to 1300 Hz (C#2 to E6) |
| Delay | About 8 ms |
| Memory | 852 bytes of state, 13 KB of buffer |
| Plugin ID | `com.lukeco11.autoshift` |

## License

MIT; see [LICENSE](LICENSE). AutoShift is built with the 1010music Plugin SDK,
which is also MIT licensed; see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
AutoShift isn't made or endorsed by 1010music.
