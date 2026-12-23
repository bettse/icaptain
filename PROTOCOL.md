# iClicker protocol notes

What iCaptain knows about what goes over the air. The multiple choice packet, ID encoding, and channel table come from [iSkipper](https://github.com/wizard97/iSkipper); the welcome packet and multiple choice ACK come from Ammar Askar's [base station write-up](https://blog.ammaraskar.com/iclicker-reverse-engineering/). The numeric and short answer parts were worked out from captures of one iClicker2 remote.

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

In base mode iCaptain transmits on the "base transmits" frequency and nothing else. Only CB has been tested on air; the rest are from iSkipper's table.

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
55 55 55 | E0 E1 ~E2 (E3 & F0 | n) nn                              ACK
```

n is the question type: 2 for multiple choice, 3 for numeric, B for short answer. The remote checks it: send the multiple choice ACK to a numeric answer and it drops out of numeric mode.

As far as I can tell the numeric and short answer packets and their ACKs weren't documented anywhere before this. They were worked out from captures of my remote (the CRC by brute force over every 16-bit polynomial).
