# Hardware test: DDJ-SB2 on macOS

Nothing here has been run on the hardware yet. The mapping (`controllers/ddj-sb2.dhmap`) was written from the
manufacturer's "List of MIDI messages" (ver. 1.00). Work through the list in order and note anything that differs.

## Start
1. `scripts/build-macos.sh`
2. Plug in the controller, then run with debug logging so every MIDI message is recorded:

       DECKHAND_LOG=debug build/DeckHand.app/Contents/MacOS/DeckHand

3. Top bar: controller name in green, audio device with 4 channels. Log: `deckhand.log` in
   `~/Library/Application Support/DeckHand`. If the name is not green, report the MIDI device name from the log (the
   mapping matches any name that contains `DDJ-SB2`).
4. Settings > Controllers: set the device to "decks 1/2" (the unit switches to decks 3 / 4 itself), and show four decks.
5. Load a track on each deck. Move every fader and knob once so DeckHand knows where they are.

## 1. Calibration (do first; each is a one-line change in the mapping)
- **Jog ticks per revolution.** Touch the platter, turn exactly one revolution, release; the log prints the tick count.
  Report it (mapping has `jog ticks_per_rev=720`, a guess).
- **Tempo fader direction.** Toward "+" should speed up. If reversed, report it (fix: `invert=1`).
- **Output channel order.** Master on the main outputs, headphones on the phones. If swapped or silent, report the log's
  "audio:" line (mapping has `master=1 phones=3`).
- **VINYL.** The mapping switches vinyl mode on at connect and lights nothing. Is the VINYL lamp lit? Does pressing
  VINYL change what the platter does (scratch / bend)? Report both.

## 2. Basics
- PLAY, CUE, SYNC, KEY LOCK (lamp follows), SHIFT + CUE (back to the start), SHIFT + KEY LOCK (tempo range),
  SHIFT + VINYL (slip).
- Platter top scratches, the wheel side bends, SHIFT + platter searches fast.
- Trim, EQ, FILTER, channel faders, crossfader, headphone CUE buttons and HEADPHONES MIX; the channel level meters move.
- BROWSE scrolls the list, SHIFT + turn scrolls fast, pressing it switches panes; LOAD loads.

## 3. Decks 3 and 4
- Press DECK on the left: PLAY, the pads, the mixer strip and LOAD on that side now act on deck 3. Same on the right for
  deck 4. Report whether the DECK lamps show the layer (nothing is sent to them).
- Report if the mixer strip does not follow the layer (the list says it sends on channels 3 / 4).

## 4. Pads
- HOT CUE: pads set / jump to hot cues 1-4, SHIFT + pad deletes; lamps show which are set.
- AUTO LOOP: 1, 2, 4, 8 beats; SHIFT + pad: 1/4, 1/2, 16, 32.
- MANUAL LOOP: in, out, exit, reloop; SHIFT + pad 1 / 2 halve / double. The MANUAL LOOP lamp is lit while a loop is on.
- SAMPLER: slots 1-4; SHIFT + pad stops a looping slot. A second press of SAMPLER: stems (mute vocals / drums / bass /
  other).
- **Which mode does SHIFT + each mode button select?** The mapping assumes SHIFT + HOT CUE = hot cue 5-8,
  SHIFT + AUTO LOOP = roll, SHIFT + MANUAL LOOP = hot loop, SHIFT + SAMPLER = bank. Report what the unit does.
- Mode lamps: HOT CUE, AUTO LOOP and SAMPLER are lit by DeckHand. Report any that stay dark or stay lit wrongly.

## 5. Effects
- FX1 drives deck 1's three effect slots, FX2 deck 2's: SHIFT + ON picks the next effect, ON switches it, the knob is
  wet / dry. Report whether the ON lamps follow.

## Not mapped
MASTER LEVEL, HEADPHONES VOL and FILTER FADE send nothing (the unit handles them). PAD TRANS, the hot loop and bank
pads, FX BEATS (SHIFT + knob), fader start and the other SHIFT variants are listed at the top of the mapping file.
