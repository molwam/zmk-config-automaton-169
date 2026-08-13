# Automaton status LEDs

The repo root doubles as a ZMK module providing the status LED behavior for the
three PWM LEDs on each half.

## Behavior

- **Boot:** LED1 -> LED2 -> LED3 light up as a battery bar, per half
  - `>= 66%`: 3 LEDs
  - `>= 33%`: 2 LEDs
  - below: 1 LED
- **Critical battery (`<= 20%`):** LED1 blinks for 500 ms; the interval shrinks as
  charge drops (5 s at the threshold down to 0.5 s at 5%)
- **Charging (USB power present):** replaces all normal battery/status animations
  on that half with a slow breath (~2 s fade in/out):
  - below 33%: LED1 breathes
  - below 66%: LED1 stays on, LED2 breathes
  - below 100%: LED1 and LED2 stay on, LED3 breathes
  - 100%: all three LEDs stay on
- **Endpoint feedback:** on BT profile switch the central uses the matching LED
  (profile 1→LED1, 2→LED2, 3→LED3): a quick double pulse when connected, or slow
  blink when the slot is open/empty. The peripheral shows its link to the central
  on LED1 using the same patterns.
  Logical LED1..LED3 are mapped reversed onto the physical pads (1↔3).
- All transitions use PWM fades.

## Configuration

Options live in [Kconfig](Kconfig) and are set in
[config/automaton169.conf](config/automaton169.conf), e.g.:

```ini
CONFIG_AUTOMATON_STATUS_LEDS=y
CONFIG_AUTOMATON_STATUS_LEDS_BRIGHTNESS=20
CONFIG_AUTOMATON_STATUS_LEDS_CRITICAL=20
```

The LEDs are declared as a `pwm-leds` node labelled `status_leds` in
[config/boards/shields/automaton169/boards/xiao_ble_nrf52840_zmk.overlay](config/boards/shields/automaton169/boards/xiao_ble_nrf52840_zmk.overlay).
Because the same LEDs are now driven by this module, ZMK's backlight feature is
disabled and the `&bl` keymap bindings were removed.
