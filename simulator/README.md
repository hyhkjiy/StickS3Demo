# Moku desktop simulator

The simulator has no package-manager or third-party runtime dependencies. It
loads the same `assets/moku/pet.json` and `spritesheet.png` that define the pet
animation package.

From the repository root, regenerate the assets when the source art changes:

```sh
python3 tools/prepare_moku_assets.py
```

Start any local static HTTP server, for example:

```sh
python3 -m http.server 8765 --bind 127.0.0.1
```

Then open:

```text
http://127.0.0.1:8765/simulator/
```

Controls:

- Click a state button or press `1` through `9`.
- Type ordinary keys to enter `WORKING`; it returns to `IDLE` after a pause.
- Hold Space or the blue device button to enter `LISTENING`.
- Enable auto demo to rotate through every state.

The visible canvas is rendered at the physical LCD resolution, `135x240`, and
only enlarged with CSS for inspection.
