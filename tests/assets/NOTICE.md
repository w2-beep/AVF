# Test assets

## Roboto-Regular.ttf

Roboto font, Copyright Google Inc., licensed under the Apache License 2.0.
Source: https://github.com/google/roboto (src/hinted/Roboto-Regular.ttf).

Used ONLY as a deterministic fixture for host-side text shaping/layout unit
tests (`test_text_shape`). It is NOT the engine's bundled font (ADR-0036 bundles
a Noto Sans CJK family for the runtime); a small Latin font suffices for the
shaping tracer-bullet tests.
