# iCaptain

A Flipper Zero app that talks to iClicker remotes. It listens for answers, and it can play base station: put text on the remote's LCD, pick the question type, and ACK answers so the remote shows its check mark.

The name is a homage to [iSkipper](https://github.com/wizard97/iSkipper), which did the original protocol work on an Arduino + RFM69.

| Listening | Base station |
|---|---|
| ![listening](screenshots/listening.png) | ![base station](screenshots/base.png) |

| Settings | Welcome text |
|---|---|
| ![settings](screenshots/settings.png) | ![welcome text editor](screenshots/welcome.png) |

## LLM disclaimer

This was written by Claude (Anthropic's model, via Claude Code) with me steering and pressing buttons on the remote. I haven't reviewed every line. It has been tested against exactly one iClicker2 remote on one Flipper, so treat it as a working experiment and not a polished app.

## What it does

- Receives multiple choice answers (A-E) and shows the remote's ID and answer
- Base mode: sends a welcome packet every second and ACKs answers
- Handles all three iClicker2 question types: multiple choice, numeric, and short answer
- Settings screen for the welcome text (8 characters), channel, and question type, saved to `/ext/apps_data/icaptain/settings.conf`

What it doesn't do (yet): act as a remote. That needs a real base station to test against, and one is in the mail.

## Controls

Main screen:

- Left/Right: channel (AA through DD)
- Up: base mode on/off
- Down: question type (ABC, Num, Alpha)
- OK: clear the counters
- Hold OK: settings
- Back: exit

Base mode always starts off, so the app never transmits until you ask it to.

## Building

```
ufbt launch
```

Built against firmware API 88.

## How it works

The stock Sub-GHz app can't see iClickers: they run 2-FSK at about 152 kbps, and a bit lasts 6.5 microseconds, which is too fast for the async path that Read RAW uses. This app puts the CC1101 into packet mode with a custom preset and does its own FIFO reads and writes over SPI (the firmware's packet helpers assume a length byte, which iClicker packets don't have).

The CC1101's sync word is 2 bytes and the iClicker's is 3 (`85 85 85`), so we sync on `85 85` and treat the third `85` as the first byte of the payload.

### Packets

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

## Limits

- Stock Flipper firmware in the US region only transmits on 915-928 MHz. The base frequency for channels AA through CA is below that, so base mode only works on CB, CC, CD, DA, DB, DC and DD. The app shows "No TX here" on the others. Receiving works on all 16.
- To change the channel on an iClicker2: hold power until the letters flash, then press the two letters.
- Tested with one iClicker2. The original iClicker and iClicker+ should work for multiple choice (same packet), but I haven't tried one.

## Credits

- [iSkipper](https://github.com/wizard97/iSkipper) (MIT): the ID encoding, answer codes, radio settings, and channel table
- Ammar Askar's [Reverse Engineering the iClicker Base Station](https://blog.ammaraskar.com/iclicker-reverse-engineering/): the welcome packet and multiple choice ACK formats

## Be decent

This is for poking at hardware you own. Don't use it to mess with someone's class.
