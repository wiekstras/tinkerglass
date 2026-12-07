# Background (`background`)

Chooses the home screen (idle) background of the goggles: More → Tinkerglass → Settings → Background.  Fresh installs show the tinkerglass background.
DJI's screensaver is left as it is: it changes pictures while the goggles are worn but idle.

| Background | What it is |
|---|---|
| tinkerglass (default) | the tinkerglass mark (two lenses, the left one with a dot, in the logo's teal-to-blue) sharp over the Contours map, its lenses backed by dark so no contour line crosses it |
| Aurora | two folding curtains at different heights: a bright green hem along a wandering lower edge, rays fading to violet above it, a faint pink fringe below; a night sky with faint stars |
| Stars | a quiet starfield with a dim band of the Milky Way across it and a dark lane of dust in the band |
| Contours | a topographic map: thin teal contour lines (every fifth one stronger) over gently shaded terrain |
| My picture | the picture you upload in the app ("Custom" there; DJI's picture while there is none) |
| DJI picture | the stock picture |

A new background shows at once: the mod asks the UI to load the picture again (on the UI
thread, through `core.display`); no restart.

The shipped backgrounds are dark (mean luminance under 40 of 255), so DJI's white text stays
readable on them and dark pixels cost the OLED screens little power. Settings from version 2
(`enabled`) keep showing what they showed until you choose something.

## The pictures

Each preset is a 1920×1080 baseline JPEG in [assets/](assets) (4:4:4 with the standard Huffman
tables, like DJI's own pictures; quality 80; 60–170 KB, about 380 KB together), installed with the
mod to `mods/background/assets/<name>.jpg`. The web app bundles the same files and shows them as
tiles in the Background card, with a Custom tile (your picture, or an upload) and DJI's (read from
the goggles), the chosen one marked; a click chooses it and the goggles show it at once. They were generated once from the code that used to draw them
(version 4.1 drew them on the goggles on first use; that generator is gone, and the old cache
files `data/background/gen-*.jpg` are removed when the mod starts). To change or add a picture:
put the JPEG (file name = the option's name in lower case) next to the others
and add the option to [mod.json](mod.json) and the table in [choice.h](choice.h); the tests check
that they agree, that each is a 1920×1080 baseline JPEG under 200 KB, dark behind the menu, the
status and the notifications.

## How it works

The stock UI loads `/system/etc/extern_bitmap/background_disconnect.jpg` once when it starts;
its image loader decodes JPEG in hardware. The mod interposes `open`/`openat` in `dji_glasses`
and serves another file for this name; `/system` is never touched. A preset is served from the
mod's own files; your picture comes from the app, which converts it to a 1920×1080 JPEG, uploads
it to `/data/vendor/tinkerglass/data/background/` (written next to it and renamed, so the mod
never reads half a picture) and then chooses "My picture"; the mod notices the new file by itself.

Tests (`pnpm test`, [test/](test)): every picture decodes, with a decoder written
separately from the encoder that made them, and meets the checks above; the choice and its
fallbacks (unknown values, no uploaded picture, version 2 settings); the settings schema.

Planned: slow procedural motion on the video plane under a transparent UI background; it
needs checks on the goggles first ([docs/architecture.md](../../docs/architecture.md#backgrounds)).
