# Default dictionary data

Upstream: https://github.com/rime/rime-pinyin-simp
Pinned revision: 0c6861ef7420ee780270ca6d993d18d4101049d0
Imported on 2026-11-28. License: Apache-2.0 (see LICENSE and AUTHORS).
Upstream identifies the dictionary as derived from Android Pinyin IME.

Unmodified upstream files (SHA-256):

- pinyin_simp.dict.yaml: e341598343a0f0f2035bb1aafc34a7f3bb7887deeecb3f60796262aaa2983e6b
- LICENSE: cfc7749b96f63bd31c3c42b5c471bf756814053e847c10f3eb003417bc523d30
- AUTHORS: f4cff0fcbca4668ac449c24a53be547e162bc60cce63fdc5d5906801a452edc4

Spinel's own spinel-ime-query compiles the text data to system.spindict at
build time. The binary contains our full-spelling and initial-spelling
indexes, with normalized spelling and merged duplicate frequencies. The
original source, license, authors and this provenance ship alongside it.
No upstream engine, executable, schema or configuration is used at runtime.
Builds are offline: no download, third-party compiler or system IME needed.

This is a modest baseline dictionary, not a claim of modern large-vocabulary
coverage. Personal learning and an explicitly supplied replacement dictionary
remain separate from these packaged data.
