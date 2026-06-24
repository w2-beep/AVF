# Test assets

## Roboto-Regular.ttf

Roboto font, Copyright Google Inc., licensed under the Apache License 2.0.
Source: https://github.com/google/roboto (src/hinted/Roboto-Regular.ttf).

Used ONLY as a deterministic fixture for host-side text shaping/layout unit
tests (`test_text_shape`). It is NOT the engine's bundled font (ADR-0036 bundles
a Noto Sans CJK family for the runtime); a small Latin font suffices for the
shaping tracer-bullet tests.

## NotoSansSC-subset.ttf

Noto Sans SC, Copyright The Noto Project Authors, licensed under the SIL Open
Font License 1.1. Source: https://github.com/google/fonts (ofl/notosanssc),
subset with `pyftsubset --text="汉字中文你好"` to a handful of Han glyphs (~4 KB).

A deterministic CJK fixture for host-side tests (`test_text_cjk`) that exercise
the engine-side stack on Chinese: HarfBuzz CJK shaping (not .notdef tofu),
FreeType outline → MSDF, and atlas/layout — the core of 剪映级花字. The Latin
Roboto fixture cannot render CJK, so a dedicated CJK face is required.
