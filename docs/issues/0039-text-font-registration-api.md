# 0039 — Font registration API (host / user fonts)

Type: AFK

## Parent

ADR-0036 (fonts are bundled + registrable).

## What to build

Let the host register additional fonts so a `TextSpec.font_id` can reference a
user-supplied font, not only the bundled set (剪映 parity: users add fonts).

A registration API (`register_font(id, …)` taking a font file path or bytes)
adds the font to the resolvable set; the core font resolver and fallback cascade
(0035) see registered fonts alongside bundled ones. The engine does not own the
font file lifecycle beyond what it needs to rasterize.

## Acceptance criteria

- [ ] A registered font id used in `TextSpec.font_id` renders with that font.
- [ ] An unknown `font_id` fails clearly at prepare (consistent with how unknown
      effect names fail today).
- [ ] Registered fonts participate in the fallback cascade (0035) like bundled
      fonts.
- [ ] Core unit tests cover resolution of a registered vs bundled vs unknown
      font id (host-side).
- [ ] Unit tests + scenario tests stay green.

## Blocked by

- 0034 (text spine: font set + TextSpec.font_id).
