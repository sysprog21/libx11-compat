These small, original test fonts contain simple triangular glyphs. They require
no host fonts or font-building tools at test time.

- `latin.ttf` is a regular Latin face.
- `cjk.otf` contains U+4E00 and U+20000 plus U+003F, so its SDL sample
  contains a glyph without covering Latin letters.
- `mono.ttc` contains regular, bold italic, and condensed bold italic mono
  faces. The normal-width bold italic face has a wider advance than the other
  faces so the test can verify that opening index 1 uses the selected face.
