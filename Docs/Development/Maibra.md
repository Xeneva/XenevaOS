# Maibra — moving live functionality between applications

> **Status (2026-11-30):** working. A button such as Calculator's "=" can be
> dragged with the mouse into another application, where it keeps working.
> Animated elements play inside the receiving application, and transfers work
> between two devices on the same network. Gestures, a safer execution model
> and some wider widget support are still to come. See
> [Implementation status](#14-implementation-status).

Maibra lets a user pick up a piece of one application, such as a button, and
drop it on any other application's window. The receiving application grows:
it takes in the element, rebuilds it with the same look and position, and from
then on the button does in the receiver what it did in the sender. The same
path works between two Xeneva devices.

---

## 1. Terms

| Term | Meaning |
|---|---|
| **Maibra app** | Any Chitralekha application. Every one of them can send and receive elements. |
| **MaibraCapsule** | The part of Chitralekha, inside every Maibra app, that receives elements, runs them and sends them on. |
| **Element** | A transferable piece of an application: its behaviour, its painting and its data, packaged as one self-contained unit. |
| **Parcel** | What actually moves: the element, its look and its saved state, sealed so it cannot change on the way. |
| **Implementer app** | The app an element was written for. It runs its own widget from the same element. |

## 2. What moves

| Part | Example for a button |
|---|---|
| **Look** | position, size, label, style, colours, font |
| **Behaviour** | what happens on click, mouse or touch, and optionally how the element paints itself |
| **Data** | the element's own working data |
| **State** | values built up so far, such as a counter |

The widget appears in the receiver at the **same position** it had in the
sender. If that spot does not fit in the receiver's window, or is already
taken, it is placed at the drop point instead.

## 3. Why an element must be written for Maibra

The code of an ordinary widget belongs to the application that created it and
only makes sense inside that application. It cannot simply be copied into
another one.

So an element is written as a **self-contained unit**: everything it does is
inside it, and it uses only the services its host offers. Because it depends on
nothing outside itself, the same element runs inside any Maibra app, and the
receiver gets exactly the sender's behaviour.

**Link mode** covers what cannot move. Only the look is transferred, and the
receiver passes clicks and other input back to the origin, which runs the real
element. It is used for elements that depend on the origin's hardware or open
files, and for devices of a different CPU architecture.

## 4. Architecture

| Component | Responsibility |
|---|---|
| Maibra broker | Coordinates transfers between applications and cleans up when one ends or an app exits. |
| MaibraCapsule | Lives in every Maibra app: starts a drag, packs and unpacks parcels, runs elements, asks for consent. |
| Element SDK | Lets developers write elements. |
| Compositor | Shows the dragged element under the pointer and decides which window it was dropped on. |
| Hand gestures | A closed fist grabs, an open hand drops. |
| Transfer service (`maibrad`) | Finds other devices and carries parcels to them. |

Three principles shape the design:

1. **One broker.** Local and remote transfers follow the same path, so every
   parcel gets the same checks.
2. **Only the compositor decides a drop.** An application can offer an element,
   but it cannot push one into another application. A parcel reaches a
   receiver only because the user released it over that receiver's window, so
   every delivery corresponds to a real user action.
3. **Network protocols stay out of the core.** Discovery and the connection to
   other devices live in a separate service.

### A local transfer

```mermaid
sequenceDiagram
    participant S as Source app
    participant B as Maibra broker
    participant C as Compositor
    participant R as Receiver app

    S->>S: user presses and drags a transferable widget
    S->>B: offer the packed element
    B-->>C: a drag has started
    C->>C: show the widget under the pointer
    C->>B: the user dropped it on this window
    B-->>R: an element is being offered
    R->>B: accept
    R->>R: unpack, rebuild the widget, start it
    R->>B: done
    B-->>S: transfer complete
    S->>S: move mode only: remove the original
```

## 5. Elements

An element is a small self-contained module. It provides a handful of standard
behaviours and the host provides the services it needs.

**An element can provide:**

- setup and cleanup, and a way to save and restore its state;
- what happens on a click, a mouse event or a touch;
- its own painting (without this, the standard look is used);
- a per-frame update, for animated elements.

Every part is optional, so an element can be pure behaviour and let the host
draw it.

**The host provides:**

- memory, text and time;
- drawing inside the element's own area;
- a way to ask for a repaint and to read the element's size and label.

**Design rules:**

- **Versioned and forward compatible.** An element built against an older host
  keeps working, and a newer element can detect a missing service and decline
  to load.
- **Drawing is confined.** An element can only draw inside its own rectangle.
- **Resources are tracked.** Whatever an element allocates is released when it
  is removed.
- **Narrow services at first.** Elements get memory, text, time and drawing.
  Wider services such as files or networking will be added later, behind user
  consent.
- **No dependence on the host's internals.** Elements work through stable
  handles, so they keep working when the toolkit changes between versions or
  devices.

All element callbacks run on the application's UI thread and are expected to
return quickly.

### Using an element in an app

An application marks a widget as transferable and names the element that
provides its behaviour:

```c
ChButton* eq = ChCreateButton(20, 200, 80, 32, "=");
ChMaibraMakeTransferable((ChWidget*)eq, "/apps/calc/equals.maibra");
```

From then on the app's own button and any transferred copy run the same
element. The Maibra SDK documentation covers writing and building elements.

## 6. The parcel

A parcel carries everything needed to rebuild an element elsewhere:

| Content | Purpose |
|---|---|
| Description | where the element came from, its name and version |
| Look | position, size, label, style, colours and font |
| Element | the code and data of the element, for each supported CPU architecture |
| State | the values the element had built up |
| Assets | images the element paints |

Parcels are checked for integrity before anything in them is used. Colours and
fonts are the ones the sender actually painted with, so a receiver with a
different theme still shows the widget the way it looked in the sender.

## 7. The Maibra broker

The broker is the one place that coordinates transfers. It follows a
transfer from start to finish:

```mermaid
stateDiagram-v2
    [*] --> Dragging
    Dragging --> Offered : dropped on an app
    Dragging --> Remote : dropped on another device
    Dragging --> Cancelled : cancelled
    Remote --> Done
    Remote --> Failed
    Offered --> Accepted
    Offered --> Rejected : declined or timed out
    Accepted --> Done
    Accepted --> Failed
    Done --> [*]
    Failed --> [*]
    Rejected --> [*]
    Cancelled --> [*]
```

What it guarantees:

1. Only the compositor can complete a drop.
2. A parcel cannot be changed once it has been offered.
3. Offers that nobody accepts expire, and the sender is told.
4. Size and quantity are limited, so one application cannot exhaust the
   system.
5. If an application exits in the middle of a transfer, the transfer is
   cancelled and its resources are released.
6. Receivers get read access to a parcel only.

## 8. Receiving an element

When an element arrives, the MaibraCapsule checks the parcel, chooses the
variant that matches the device, and starts it inside the application. Elements
are loaded only after the checks pass, and they are unloaded, with everything
they allocated, when the last copy is removed. If no variant matches the
device, the element is run in Link mode instead.

## 9. Compositor and input

### Starting a drag

- **Mouse:** press and hold on a transferable widget, then move. A normal click
  still clicks.
- **Hand:** a closed fist over a widget grabs it, moving the fist drags, and
  opening the hand drops.
- **Cancel:** Escape, an open hand outside any window, or dropping it back onto
  the window it came from.

### What the compositor does

1. Shows a ghost of the widget under the pointer while it is dragged.
2. On release, finds the window under the pointer and hands the drop to the
   broker.
3. A drop on a device portal sends the element to that device.

## 10. Receiver flow

1. The receiving app is told that an element is being offered.
2. It checks its policy and, if needed, asks the user for consent before
   anything is loaded.
3. It accepts and checks the parcel.
4. It chooses a position: the original one if it fits, otherwise the drop
   point.
5. It loads the element, or uses Link mode when there is no matching variant.
6. It rebuilds the widget with the same look, restores the saved state and
   shows it.
7. It reports the result. In move mode the source then removes its original.

### Default consent policy

| Parcel contains | Origin | Default |
|---|---|---|
| look only, or Link mode | this device | accept |
| element, signed by the system | this device | accept |
| element, unsigned | this device | ask once per origin app and element |
| element | paired remote device | ask every time |
| anything | unpaired remote device | reject |

An app can narrow this: accept nothing, accept only looks, or accept elements.

### Persistence

Accepted elements and their positions are remembered, so transferred widgets
come back when the receiving app restarts. This is planned.

## 11. Remote transfer

- **Discovery.** Devices on the same network announce themselves and appear as
  portals at the edge of the screen while an element is being dragged.
- **The transfer.** Dropping an element on a portal sends it to that device.
  There it appears attached to the pointer, and the user drops it into an app.
- **Mixed architectures.** A parcel can carry the element for more than one
  CPU architecture. If the receiver's architecture is missing, the element
  arrives in Link mode.
- **Bluetooth.** Devices can also find and send to each other over Bluetooth,
  with no router needed. This has not yet been tried on real hardware.
- **Security.** Pairing and encryption are not in place yet. Use remote
  transfer on networks and between devices you trust.

## 12. Moving graphics

Animated elements, such as a spinning dial, a live meter or a small game, use
the same mechanism:

- an animated element is updated on every frame, and only its own area is
  redrawn;
- its animation state moves with it, so it continues in the receiver instead of
  restarting;
- while it is dragged it keeps animating under the pointer;
- between devices only the element and its state cross the network. The
  receiver draws every frame itself, so no video is streamed.

## 13. Known limits

- **Elements are not yet sandboxed.** An element runs with the privileges of the
  application that received it. Consent and signing are the protection until
  stronger isolation is added.
- **A faulty element can take its host application down.** Stronger isolation
  is planned.
- **Elements have to be written for Maibra.** Existing widgets are not
  transferable until their behaviour is moved into an element.
- **An element needs a matching architecture,** or a parcel that carries more
  than one. Otherwise Link mode is used.

## 14. Implementation status

### What exists

| Piece | State |
|---|---|
| Maibra broker | working |
| Maibra library and element SDK | working |
| Transfer service between devices | working over the network; discovery between two devices still to be verified |
| MaibraCapsule in Chitralekha | working: drag, packing, loading, widget rebuild |
| First element: Calculator "=" | working, runs inside XENotes |
| Compositor drag and drop | working in the flat and the 3D desktop; device portals and remote arrivals |
| Moving graphics | working: Phulbari frames play inside XENotes |
| Pathik demo | working: a character that travels between apps, the desktop and devices |
| Bluetooth transfer | written, not yet tried on hardware |
| Gestures, Link mode, persistence | not started |

### Demos

**Calculator "=" into XENotes.** Press and drag the "=" button out of
Calculator and drop it into a XENotes window. It appears at the same position
and works there: clicking it evaluates the note's current line and appends the
result.

**Phulbari frames into XENotes.** A frame of Phulbari's film can be dragged out
of its window and dropped into XENotes, where it keeps playing, and can be
paused with a click. Two frames dropped seconds apart play side by side.

**Pathik.** Pathik is a small character who lives in his own window. He can be
dragged out of it, left on the desktop where he walks along the bottom of the
screen, sent to another device, and brought home again. He remembers how many
trips he has made.

**Between devices.** While an element is carried, every known device appears as
a portal at the right edge of the screen. Releasing over a portal sends the
element. On the other device it follows the pointer until it is placed in an
app, or sent on or back. An element that has arrived can be dragged out again
like any other.

### Limits of the current version

- Only buttons and surface elements can be rebuilt on arrival.
- A received widget is painted over the receiver's own widgets.
- Nothing persists across a restart yet.
- Elements are not yet isolated from the application that runs them.

## 15. Roadmap

| Phase | Goal | Done when |
|---|---|---|
| **1. Basics** | Package and rebuild an element | A widget can be saved, removed and rebuilt with the same look and behaviour |
| **2. Broker** | Coordinate transfers | Offers, accepts, rejections, timeouts and exits are all handled without leaks |
| **3. Drag and drop** | First end-to-end demo | Calculator's "=" can be dragged into XENotes by mouse, then by hand |
| **4. Depth** | Day-to-day use | Move mode, persistence, Link mode, more widget types |
| **5. Moving graphics** | Animated elements | An animated element keeps moving while dragged and continues in the receiver |
| **6. Wi-Fi** | Transfer between devices | An element dragged on one device arrives in an app on another |
| **7. Bluetooth** | Second way to connect | The same demo with Wi-Fi off |
| **8. Hardening** | Safe to leave on | Signed elements, isolation of faulty elements and wider testing |

## 16. Open decisions

1. **Placement.** Keep the source position and fall back to the drop point (the
   current design), or always place at the drop point.
2. **Copy or move by default.** Copy unless the source asks for move (the
   current design).
3. **Unsandboxed elements before hardening.** Is it acceptable to run them
   behind consent for now, or should remote transfers be Link-only until
   isolation exists?
4. **Remote arrival.** A drag attached to the pointer (the current design), or a
   "received" shelf the user drags from later.
5. **Services for elements.** Memory, text, time and drawing only (the current
   design), or also read-only file access.
