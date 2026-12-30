# iClicker protocol notes

What iCaptain knows about what goes over the air. The multiple choice packet, ID encoding, and channel table come from [iSkipper](https://github.com/wizard97/iSkipper); the welcome packet and multiple choice ACK come from Ammar Askar's [base station write-up](https://blog.ammaraskar.com/iclicker-reverse-engineering/). The numeric and short answer parts were worked out from captures of one iClicker2 remote. Everything was later checked against a real iClicker 2 base station (firmware 6.02) and a disassembly of that firmware; the last two sections say what was confirmed and how.

## Radio

- 2-FSK, about 152 kbps, roughly 225 kHz deviation, MSB first
- No whitening, no encryption
- A `AA` preamble, then the sync bytes shown below
- Each two-letter channel is a pair of frequencies: one the remote transmits on, one the base replies on. AA (the default) is 917.0 / 903.5 MHz.

## Channels

| Channel | Remote transmits (MHz) | Base transmits (MHz) |
|---|---|---|
| AA | 917.0 | 903.5 |
| AB | 913.0 | 904.5 |
| AC | 914.0 | 906.0 |
| AD | 915.0 | 907.5 |
| BA | 916.0 | 908.5 |
| BB | 919.0 | 910.0 |
| BC | 920.0 | 911.5 |
| BD | 921.0 | 912.5 |
| CA | 922.0 | 914.0 |
| CB | 923.0 | 915.5 |
| CC | 907.0 | 916.5 |
| CD | 908.0 | 918.0 |
| DA | 905.5 | 919.0 |
| DB | 909.0 | 920.5 |
| DC | 911.0 | 922.0 |
| DD | 910.0 | 923.0 |

In base mode iCaptain transmits on the "base transmits" frequency and nothing else. The whole table matches a disassembly of base firmware v6.02. On air, CB was tested with a real remote and DD with both a real remote and a real base (which listens on 910.0 and transmits on 923.0, as the table says).

## Packets

Remote to base, multiple choice:

```
85 85 85 | E0 E1 E2 (E3 & F0 | answer) | sum
```

E0-E3 are a bit-shuffled copy of the ID printed on the back of the remote. Answer is A=1, B=5, C=D, D=E, E=A, and 2 is a ping (the Refresh button on an iClicker2).

Numeric (12 bytes) and short answer (15 bytes):

```
85 85 85 | E0 E1 E2 (E3 & F0 | 3) | 33 | 8 nibbles | point | CRC16
85 85 85 | E0 E1 E2 (E3 & F0 | B) | BB | 8 bytes   | CRC16
```

- Numeric nibbles: 1 unused, 2-B are digits 0-9, C is E, D is minus, E is ^. The decimal point doesn't take a position: the high nibble of the next byte is a mask saying which character it follows.
- Short answer bytes: 01 unused, 03 is A through 1C for Z. I haven't sampled digits or symbols (entering text with up/down keys gets old fast).
- CRC is CRC-16/CCITT-FALSE over everything from E0 up to the CRC.

Base to remote:

```
55 55 55 36 36 36 | 8 chars | mode1 | count lo hi | mode2 | sum     welcome
55 55 55 | E0 E1 E2 E3                                             ACK, multiple choice (an echo)
55 55 55 | E0 E1 ~E2 (E3 & F0 | n) nn                              ACK, numeric and short answer
```

n is the question type: 3 for numeric, B for short answer (and 2 for multiple choice, though a real base only uses that form when the wrong kind of answer arrives; see the end of this file). The remote checks it: send n = 2 to a numeric answer and it drops out of numeric mode.

As far as I can tell the numeric and short answer packets and their ACKs weren't documented anywhere before this. They were worked out from captures of my remote (the CRC by brute force over every 16-bit polynomial).

## What the base firmware adds

From a disassembly of base firmware v6.02 (the dump in [ammaraskar/iClicker-base-reversing](https://github.com/ammaraskar/iClicker-base-reversing)). These were read from code first; the real base later confirmed the echo ACK, the closed ACK, and the welcome packet. The extra packet types and the 55 / 00 substitution are still from code only.

- A real base answers a multiple choice packet by echoing it: `55 55 55 E0 E1 E2 E3`, with E2 not inverted. iCaptain now does the same, and my remote shows a check mark for it. The `2 / 22` form it used to send (which my remote showed a check mark for) is what a real base sends when some other packet type arrives during a multiple choice question. In general the ACK carries the current question type, whatever was received.
- Poll closed: `55 55 55 E0 E1 ~E2 (E3 & F0 | 6) 66`, and the welcome packet switches to the multiple choice mode bytes.
- The base checks that the byte after the ID (`33`, `BB`) is the type nibble doubled, and never looks at the numeric point byte.
- There are more packet types: 4 and C (14 and 17 bytes, "sequence" numeric and alphanumeric, with ACKs `4 / 44` and `C / CC` followed by a count) and 7 and 8 (23 and 25 bytes). I haven't seen a remote send any of these.
- If E0 is 0x55 or 0x00 the base substitutes 0x99 or 0x66: in place in the numeric and short answer ACKs, and in the echo by appending a second copy, `55 55 55 E0 E1 E2 E3 | 99 E1 E2 E3`. Presumably a remote with such an ID listens for the substitute, since 55 looks like preamble. iCaptain does the same; about 1 remote in 128 is affected, and mine isn't one of them.
- A real base sends the welcome packet about every 2 seconds (iCaptain: every second), and its default text is WELCOME.

## Checked against a real base

With an iClicker 2 base (firmware 6.02) driven over USB, iCaptain sending as a saved remote, and my real remote answering both the base and iCaptain:

- The base receives iCaptain's multiple choice packets and reports the right ID and answer.
- The base's welcome packet is on the "base transmits" frequency and matches the layout above. Tested on channel DD (923.0 MHz).
- With the poll closed, the base answers `55 55 55 E0 E1 ~E2 (E3 & F0 | 6) 66`, about 1.5 ms after the packet.
- With the poll open, the ACK comes much sooner: a receiver that takes 0.45 ms to start listening misses it. iCaptain's turnaround had to be cut to one SPI session to catch it. A CC1101 has to retune by 5 to 13 MHz between sending and listening, so this needs the synthesizer calibration for both frequencies saved in advance.
- The base ACKs a ping (the Refresh button) like any other packet, so the reply tells the remote the question type: an echo for multiple choice, `3 / 33` for numeric, `B / BB` for text. iCaptain's "hold OK" on the emulate screen relies on this, and it worked for all three.
- iCaptain's numeric and text packets, sent as a saved remote, are accepted by the base and come out of its USB side byte for byte like the ones from my real remote.
- A base has to ACK a ping, not answer it with a welcome packet. iCaptain used to send a welcome in reply and my iClicker 2 showed NO BASE on Refresh; with an ACK (the echo, in a multiple choice question) it shows READY, the same as with the real base.
- My real remote on the real base: check marks for A-E, `12.5` and `AB`, and over USB the base reports them as `02 13`, `02 1A` and `02 1B` carrying the same bytes the remote put on the air. The base never interprets a number or text; it passes the bytes through.
- My real remote on iCaptain's base mode: READY on Refresh and a check mark for A, using the echo ACK.
