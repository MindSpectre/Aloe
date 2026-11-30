# Aloe under the hood

`index.html` in this folder is one page that shows how Aloe's modules depend on each other and what the stack does,
call by call, to the packets and the state it holds. GitHub shows it as source: open it from a checkout in a browser.

```bash
xdg-open docs/design/index.html        # or open the file in any current browser; no server, no network
```

The page has two parts.

- **The map**: every module, its sub-targets and the links CMake declares between them, drawn as the layering (the
  links no other path implies) or as every declared link. Click a module for its sub-targets, the types it is known
  for and its page under `docs/architecture/`.
- **The traces**: the stack's main flows, each following one scenario script under `tests/scenarios/tcp/`. A trace is a
  sequence of steps, one row each, with the lanes (the peer, the program, the queue, the IP brick, the TCP parts, the
  wheel) as columns. Step through with the buttons, the arrow keys or a link: `index.html#send-and-ack/7` opens step 7
  of that trace. Beside the steps is the state after the current one: the connection, the congestion window, the
  timers, the retransmission queue, what is held on the receive side, and who owns each packet. A value with a ✓ was
  recorded by a run of the script at that line; the rest is read from the code. **Show all steps** lists every trace
  as text, for reading straight through or printing.

## Files

| File | What it holds |
|---|---|
| `index.html` | The page; it loads everything below, the traces in the picker's order. |
| `style.css` | Colours as tokens, light and dark, the layout, print. |
| `viewer.js` | The engine: what each step leaves in the state, and the rendering. |
| `selftest.js` | The engine's self-test: `index.html?selftest` writes `PASS n` at the bottom of the page. |
| `captured-keys.js` | The state keys a run of a script records (see `docs/architecture/scenario.md`, "Capturing the state"). |
| `map.js` | The modules and their links. |
| `traces/<id>.js` | One trace each. |

Every data file (`map.js`, `captured-keys.js`, `traces/*.js`) is one call whose argument is strict JSON, and nothing
else: `Aloe.trace({...});`. A query `?theme=dark` or `?theme=light` forces a theme, `?all` opens on every trace as
text, and `?map=declared` or `?module=tcp` opens the map on that view or that module's card.

## Adding or changing a trace

1. Run the capture for the trace's script and keep the JSON beside you:
   `./build/debug/tests/unit_tests/scenarios/scenario_capture tests/scenarios/tcp/<area>/<name>.pkt`.
2. Read the code from the trace's entry point, call by call, in `common/`. Note every hop that changes state or crosses
   a lane, with its function and file.
3. Write `traces/<id>.js`: the header (`id`, `title`, `summary`, `script`, `descriptor`, `lanes`, `initial`) and one step
   per hop, about ten to twenty-five. A step has `lane`, `call` (`Class::function`), `at` (the file that defines it),
   `text` (what happens and why), and may have `from` (the caller's lane), `wire` (`{"dir": "in", "segment": "..."}`
   in the script's notation), `set` (`{group: {key: value}}`, a `null` deleting the key), `line` (the script line this
   step completes) and `see` (the module page's section with the rule). Every script line is completed by a step; one
   step may complete a run of lines that repeat what is already shown. Values at a `line` step whose key is in
   `captured-keys.js` are copied from the capture.
4. Add its `<script>` to `index.html`.
5. Check it, as below, and look at it.

A change to a traced flow, to a cited function or to a module's links updates this page in the same change.

## Checking it

```bash
python3 scripts/check-design-traces.py                                   # names, files, lanes, the map against CMake
python3 scripts/check-design-traces.py --build build/debug               # and every trace's state against a run
python3 scripts/check-design-traces.py --build build/debug --browser google-chrome   # and the page in headless Chrome
```
