# Spinel Modern Chinese Lexicon & Bigram Data

Authored by SpinelOS contributors for Spinel Input Method under the Apache-2.0
license (see LICENSE). No commercial IME dictionary or unlicensed corpus was
copied. Trademark and product names are included strictly to facilitate text
input; no affiliation or endorsement is implied.

Files in this directory:

- `modern.tsv`: Curated modern Chinese vocabulary (internet/apps, AI/ML,
  software engineering, Linux/desktop, hardware/gaming, workplace/finance,
  daily life/food/travel, health, common expressions, idioms, cities/districts,
  and frequency calibration for underrepresented modern terms).
- `bigrams.tsv`: Curated bigram transition weights used by the DP decoder and
  session context scorer to improve phrase and sentence disambiguation.

`spinel-ime-query` merges `modern.tsv` with the unmodified baseline
`pinyin-simp` dictionary at build time to produce `system.spindict`.
