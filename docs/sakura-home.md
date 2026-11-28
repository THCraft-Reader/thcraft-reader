# Sakura home screen

Select **Settings → Display → UI Theme → Sakura**. Only the home screen
changes; other screens keep the Lyra look.

The home screen is a picture of Sakura reading in a library, with seven signs.
When you move between signs with the buttons, the focused sign turns black,
Sakura turns her head and eyes toward it, and the petals at the window move.
This happens in the same screen refresh as the focus change. The home screen
does not redraw on a timer.

The header at the top shows the name and a short tagline on the left, a large
clock in the middle and the battery level on the right. They update only when
the screen redraws, for example after a button press.

In Night mode the home screen uses night pictures: the library is dark with
light lines, and only Sakura, the cat and the lamp stay lit. The header and
signs are black with white text, and the focused sign turns white.

## Install the pictures

The pictures are not part of the firmware. Copy the `themes` folder from
`themepacks/sakura/sd/` to the root of the SD card, so that the files are in
`/themes/sakura/` (about 5 MB). The folder holds 24 pictures at 480 × 800
and, in `/themes/sakura/552/`, 24 pictures at 552 × 768 for the EEGO A4.
Each of these folders has a `night` folder with the Night mode pictures. When
you update the firmware, copy the `themes` folder again, because newer
firmware can need new pictures. You can delete an old `/themes/sakura/768/`
folder; the firmware no longer uses it.

Without the pictures, home shows the sign outlines and the message **Copy the
Sakura pictures to /themes/sakura on the SD card**. The signs still work.

Home is always shown in portrait. Sakura uses the 480 × 800 pictures on
screens at least 480 pixels wide and 792 pixels tall (for example X4, X4 C,
X4 Pro, X3, Metalio E-INK 4 and OnePage), and the EEGO A4 pictures on screens
at least 552 × 760. The EEGO A4 pictures fill the whole width: the picture is
15% larger, and the top of the room, above the signs, is left out. On the
792-pixel X3 the blank strip at the bottom is a little shorter. On larger
screens the picture is centered. On smaller screens home uses the default
layout, and the Sakura setting has no effect.

## Signs

| Sign | Opens | Sakura looks |
| --- | --- | --- |
| Library | Library | up and left |
| Resume | The book you read last | up and right |
| Connect | File Transfer | left |
| Plugins (OPDS when plugins are off and an OPDS server is saved) | Plugins or OPDS | right |
| Stats | Reading Stats | down and left |
| Files | File browser | down |
| Settings | Settings | down and right |

When the sign shows Plugins, OPDS is under **Connect** (File Transfer).
A label that is too wide for its sign is drawn in a smaller font, and
shortened if it still does not fit.

## Buttons

| Button | Action |
| --- | --- |
| Left / Right | Previous or next sign, in reading order. |
| Up / Down (side buttons) | The sign above or below. |
| Confirm | Open the focused sign. |
| Back | Resume the current book. |

On touch devices there is no focus, so Sakura looks straight ahead. When you
tap a sign, it turns black and Sakura looks at it for a moment (0.3 seconds
after the screen updates), then the sign opens. Resume does nothing when there
is no book to resume. Other taps and buttons are ignored during that moment.

## Change the pictures

The source art is in `themepacks/sakura/source/`:

* `background.webp`: the room with blank signs, blank glasses lenses, a blank
  header box at the top and a 3:5 shape.
* `eyes.webp`: pairs of eyes for six gaze directions (up-left, up-right, left,
  center, right and down). The script makes down-left and down-right by moving
  the pupils of the down pair.
* `petals.webp`: three petal frames side by side.

Rebuild the pictures with:

```bash
python3 scripts/generate_sakura_theme.py
```

The script puts the eyes into the lenses, tilts the head a few pixels toward
each sign, adds each petal frame over the window and converts the results to
1-bit BMP files, once for each picture size. It then makes the night
pictures: the room is darkened outside the areas set by `NIGHT_LIGHTS`, and
each file is inverted because the device inverts the whole home in Night mode.
It stops with an error when a sign is not where the firmware expects it, or
does not fit in a picture size. If you move the signs, update `SIGNS` in the
script and in `src/activities/home/SakuraHomeActivity.cpp`. To add a picture
size, update `SETS` in the script and `ART_SETS` in the same C++ file.
