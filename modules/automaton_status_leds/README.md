# Automaton status LEDs

Custom ZMK module for the Automaton 169's three PWM status LEDs.

## Behavior

- **Boot:** lights LED1 → LED2 → LED3 as a battery bar
  - ≥66%: 3 LEDs
  - ≥33%: 2 LEDs
  - below: 1 LED
- **Critical battery (≤20%):** LED1 blinks for 500ms; interval shortens as charge drops (5s → 0.5s)
- **BT profile switch (central):** short flash if connected, slow blink if open/empty slot
- Soft PWM fades for animations

## Config knobs (`automaton169.conf`)

See `modules/automaton_status_leds/Kconfig`.
