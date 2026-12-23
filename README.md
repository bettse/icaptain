# iCaptain

A Flipper Zero app that talks to iClicker remotes. It listens for answers, and it can play base station: put text on the remote's LCD, pick the question type, and ACK answers so the remote shows its check mark.

The name is a homage to [iSkipper](https://github.com/wizard97/iSkipper), which did the original protocol work on an Arduino + RFM69.

| Listening | Starting the base |
|---|---|
| ![listening](screenshots/listening.png) | ![confirm](screenshots/confirm.png) |

| Transmitting | Settings |
|---|---|
| ![base station](screenshots/base.png) | ![settings](screenshots/settings.png) |

| Tally | Numeric answer |
|---|---|
| ![tally](screenshots/tally.png) | ![numeric entry](screenshots/entry.png) |

| Welcome text |
|---|
| ![welcome text editor](screenshots/welcome.png) |

(The tally and numeric screenshots use made-up data: I only own one remote.)

## LLM disclaimer

This was written by Claude (Anthropic's model, via Claude Code) with me steering and pressing buttons on the remote. I haven't reviewed every line. It has been tested against exactly one iClicker2 remote on one Flipper, so treat it as a working experiment and not a polished app.

## What it does

- Receives multiple choice answers (A-E) and shows the remote's ID and answer
- Keeps a live tally of A-E with the leader highlighted. Each remote counts once, under its latest answer.
- Base mode: sends a welcome packet every second and ACKs answers
- Handles all three iClicker2 question types: multiple choice, numeric, and short answer
- Settings screen for the welcome text (8 characters), channel, and question type, saved to `/ext/apps_data/icaptain/settings.conf`

What it doesn't do (yet): act as a remote. That needs a real base station to test against, and one is in the mail.

## Controls

The main screen has a button bar, so most of this is on screen:

- Left: Config (channel, answer type, welcome text, and the frequency the base will transmit on)
- OK: start the base station. It asks first and tells you the frequency. While it's running the header is inverted and reads `TX <MHz>`, and OK stops it.
- Hold OK: clear the tally
- Right: next answer type (A-E, Num, Text). Also clears, since it's a new question.
- Up/Down: channel (AA through DD). Changing channel stops the base, so you confirm the new frequency before transmitting on it.
- Back: exit

The base never starts on its own: not at launch, and not from a single key press.

## Building

```
ufbt launch
```

Built against firmware API 88.

## How it works

The stock Sub-GHz app can't see iClickers: they run 2-FSK at about 152 kbps, and a bit lasts 6.5 microseconds, which is too fast for the async path that Read RAW uses. This app puts the CC1101 into packet mode with a custom preset and does its own FIFO reads and writes over SPI (the firmware's packet helpers assume a length byte, which iClicker packets don't have).

The CC1101's sync word is 2 bytes and the iClicker's is 3 (`85 85 85`), so we sync on `85 85` and treat the third `85` as the first byte of the payload.

The packet formats (answers, welcome, ACKs) are written up in [PROTOCOL.md](PROTOCOL.md).

## Limits

- The app does not check the Flipper's region setting before transmitting. In base mode it transmits on the base frequency of whatever channel you pick, so picking a channel that's legal where you are is on you. The frequencies are in [PROTOCOL.md](PROTOCOL.md#channels). iClickers live in 902-928 MHz, which is a license-free band in the Americas and not in most other places (Europe, for one).
- Listening never transmits.
- To change the channel on an iClicker2: hold power until the letters flash, then press the two letters.
- Tested with one iClicker2. The original iClicker and iClicker+ should work for multiple choice (same packet), but I haven't tried one.

## Credits

- [iSkipper](https://github.com/wizard97/iSkipper) (MIT): the ID encoding, answer codes, radio settings, and channel table
- Ammar Askar's [Reverse Engineering the iClicker Base Station](https://blog.ammaraskar.com/iclicker-reverse-engineering/): the welcome packet and multiple choice ACK formats

## Be decent

This is for poking at hardware you own. Don't use it to mess with someone's class.
