# Gift box for the 4" round FlightScnr (Waveshare ESP32-P4 4C)

A 3D-printed presentation box in the style of a phone box. The short lid slides slowly off a tall base. Under it, a printed card lies flat on the screen. Lift the card and the radar is face-up in a white cradle, its round screen looking straight at you.

<p align="center">
  <img src="images/box-open.png" width="420" alt="Box with the lid off, showing the cradle inside">
  <img src="images/cradle.png" width="420" alt="The cradle on its own: a smooth V-shaped valley">
</p>

The box is designed for the screen-up pose of a 126 x 126 x 120 mm wedge stand that holds the 126 mm round display. The stand model itself is **not included** (its source and licence are unconfirmed). The cradle shape was generated from it.

## Parts

| File | What | Print |
|---|---|---|
| `print/box-base.stl` | Tall base with the inner collar the lid slides on, a card-lift notch at the front and two finger scoops at the sides | Open side up, no supports |
| `print/box-lid.stl` | Short (35 mm) slide-off lid | Upside down (top on the plate), no supports |
| `print/box-cradle.stl` | Smooth V-shaped cradle that holds the radar screen-up | Flat side down, no supports |
| `print/fit-test-base-ring.stl` | Top 36 mm of the base (collar plus 4 mm of band) | Band side down |
| `print/fit-test-lid-ring.stl` | Bottom 20 mm of the lid | Either way up |

Closed size: 141.8 x 141.8 x 135.4 mm. Everything fits a 256 mm class bed.

## Before the full print: slide fit test

Print the two fit-test rings and slide the lid ring down over the base ring's collar. It should go on smoothly with light, even drag and no rattle.

- Too tight: raise `gap` (lid slide gap per side, now 0.3 mm) to 0.35-0.4 mm.
- Too loose: lower it to 0.2-0.25 mm.

Then re-export the parts from the design. The rings have no lid top, so they test the fit, not the slow air-cushion drop that the full lid gives.

## Card

The card lies on the screen inside the collar, which is 130.0 x 130.0 mm with 2.1 mm corners. Trim it to **129 x 129 mm** with about 3 mm rounded corners, no more than 0.8 mm thick. The screen's top edge points to the back of the box. Keep the middle of the front edge clear, where the lift notch is.

## Colours

The box was made for someone who is red-green colour blind, so the parts contrast in lightness, not hue: lid and base in matte charcoal, cradle in white, stand in black (it blends with the screen bezel). Avoid telling parts apart only by red against green.

## Editing

The parts come from a parametric SolidCraft design. It isn't in this repo (33 MB, mostly the cradle mesh); ask the maintainer for `flightradar-gift-box.sc`. Its main parameters:

| Parameter | Value | Meaning |
|---|---|---|
| `gap` | 0.3 mm | Lid slide gap per side |
| `clr` | 2 mm | Room around the radar |
| `dev_w`, `dev_d` | 126 mm | Radar footprint |
| `dev_h` | 126.3 mm | Radar height, screen-up, including about 6 mm of glass above the stand's rim. Measure yours |
| `lid_h` | 35 mm | Lid height |
| `r_out` | 8 mm | Outer corner radius |
| `tc`, `tl`, `fl`, `lt` | 3.2 / 2.4 / 2.4 / 2.4 mm | Collar, lid wall, floor and lid top thickness |

The cradle is a mesh, not a parametric feature. To fit a different stand, export the stand from the design as a binary STL in its box pose and run:

```
python make_cradle.py stand_placed.stl box-cradle.stl
```

It blurs the stand's underside into a smooth valley with at least 1 mm of clearance, and prints the closest gap (it must stay above 0).

## Licence

Part of this FlightScnr fork: [CC BY-NC-SA 4.0](../../LICENSE). Non-commercial; credit FlightScnr.
