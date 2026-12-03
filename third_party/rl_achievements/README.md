# rl_achievements: Recomp Achievements SDK (vendored)

Upstream: [elripalda/RecompAchievements](https://github.com/elripalda/RecompAchievements), commit
`ba51afdb16f59bd6bb3a7171a39c9b7ef2ae96f6` (2026-12-02), SDK format version 1. Unmodified.

Licence: Recomp Achievements License 1.0 (`LICENSE`): free for any game (section 2), which is how Monado uses it.
Section 3 restricts launchers and front-ends: Monado's own launcher (`tools/launcher/`) must not use this code or read
the channel. The bundled rcheevos (`sdk/third_party/rcheevos/LICENSE`, `VERSION`) and cJSON
(`sdk/third_party/cjson/LICENSE`) keep their MIT licences.

What is kept: `sdk/include`, `sdk/src`, the rcheevos `include/` and `src/{runtime,util}` sources, cJSON, and the
licences. Upstream's tests, bridges, docs and examples are not vendored.

How Monado builds it: `runtime/host/rl_achievements_sdk.c` compiles all of it as one translation unit (hidden
visibility, warnings off). It needs these include paths, which every build path passes for that unit only:

    third_party/rl_achievements/sdk/include
    third_party/rl_achievements/sdk/third_party/rcheevos/include
    third_party/rl_achievements/sdk/third_party/rcheevos/src
    third_party/rl_achievements/sdk/third_party/cjson

How Monado uses it: `runtime/hle/achievements.c` (see `docs/guides/RECOMPLAUNCHER.md`).

To bump: replace these files from the new upstream commit, update the commit above and in `NOTICE.md`, then run
`python3 -m unittest tests.unit.test_recomplauncher_achievements`.
