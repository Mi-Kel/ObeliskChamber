# Trinity (vendored)

The Trinity launcher page: the shared plugin layer for EmblemWeave, fefw-recomp and ObeliskChamber, by XiØN
(github.com/XiONDiGiTaL/Trinity, MIT licence, see LICENSE in this folder).

Copied from Trinity commit aa1f627 (2026-11-25) by its `integrations/sync-trinity.ps1`: `catalog.json`, `prefixes.json`,
`prefix-core.mjs`, `trinity-ui.js`, `trinity.css` and `trinity.png` here, and its ObeliskChamber adapter as
`../pages/trinity.js`. The page is wired in by Trinity's `integrations/patches/obelisk-launcher.patch` (the `PAGES` entry in
`main.js`, the CSS import and the `nav.trinity` / `nav.trinityHelp` strings).

Don't edit these files here: change them in Trinity and copy them again with the sync script.
