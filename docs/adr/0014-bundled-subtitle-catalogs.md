# ADR 0014 — Bundle project subtitle catalogs

- Status: Proposed
- Date: 2026-12-07

## Decision

Allow release subtitle catalogs in `translations/` under Article I. Each
row contains two packet fingerprints, a media ID, a duration, and a
project-authored caption. The catalogs contain no audio, game text tables,
or game binaries. The existing packaging guard continues to check the
repository and release trees.

The English catalog ships by default. Reviewed translations may be added
later. The release packagers place the catalogs in `translations/` beside
the executable and the runtime selects the configured language with English
as fallback.

## Reason

New installs can display captions for Japanese gameplay dialogue immediately.
The matching audio still comes from the player's own game.

## Alternatives considered

Generating a catalog on each player's machine still requires distributing the
reviewed captions separately and adds a setup step for every player.
