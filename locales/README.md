# In-game menu translations

The F1 settings menu reads optional translation tables from `locales/<name>.ini`
next to `fefw_rt.dll` (or `ObeliskChamber.exe`, wherever the binary lives).

## Enabling a language

Set `[gfx] ui_language` in `ObeliskChamber.ini` to the table name without `.ini`
(`zh` loads `locales/zh.ini`). `auto`, `en`, or an empty value keeps the
built-in English strings.

## Table format

UTF-8 text, one pair per line:

```
English source string = Translated string
```

- The key is the exact English string as it appears in the menu (trimmed).
- Lines starting with `#` or `;` are comments.
- A tab can be used as the separator instead of `=` for keys that themselves
  contain an equals sign.
- A missing key, a partial table, or a broken file is safe: the menu simply
  falls back to the English string.
- Format specifiers (`%s`, `%d`, `%.1f`, `%%`, ...) in a translation must match
  the English key in type and order. The menu hands some strings to printf, so
  an entry whose specifiers differ is dropped at load, stays English, and is
  listed in the log. `%%` is a literal `%` and needs no counterpart beyond the
  key's own `%%`.
- A `*` width or precision reads an argument of its own, so it is part of the
  comparison: `%*d` must stay `%*d` and may not become `%d`, and `%.*f` may not
  become `%.2f`. Both sides are compared as a list of arguments
  (`%*d` is `*` then `d`, `%ls` is `ls`), so moving an argument from the width
  to the value, or reordering two conversions, is caught as well.
- `%n` is refused outright: it writes through a pointer the caller never
  passed, and no menu string uses one, so any entry that contains it is dropped
  whatever the English key says.
- A percent that is not a conversion is plain text and is left alone, which is
  why prose such as `1% low` or `100% (native)` needs no escaping.

## Where the tables live

`make-release.ps1` puts this folder into the release package, and the launcher
copies any `<name>.ini` it finds there into the run folder
(`<game folder>/locales/`) before the first start and before every Play.

## Keeping the shipped table up to date

The launcher records the SHA-256 of each table it puts in place in
`locales/.shipped` (one `<sha256> <file name>` line per table). An update from
inside the launcher, or a newer package copied in, replaces a table only while
its hash still matches that record, so fixes to `zh.ini` reach players on their
own, and a table the player edited since keeps winning over the shipped one.
Tables the player wrote themselves (names the package does not ship) are never
touched.

Copies from before the record (0.3.6 and older) have no `.shipped` line. The
first time the launcher meets one, it replaces it with the shipped table and
keeps the previous copy next to it as `<name>.ini.bak`, in case the player had
edited it. To keep an edited table, copy it back from the `.bak`: from then on
the record tells it apart.

Two limits. An update from 0.3.6 itself runs 0.3.6's installer, which still
skips existing tables, so the first shipped table to arrive this way comes with
the update after that one. And a newer package unzipped over the install by
hand replaces the table without updating the record, so the launcher then takes
it for the player's own; delete `locales/.shipped` to start the record again.

## Two kinds of language packs

The project has two independent language systems; they do not share files:

| | In-game F1 menu | Launcher window |
| --- | --- | --- |
| File | `locales/<code>.ini` (next to `fefw_rt.dll`) | `locales/<code>.json` (next to `ObeliskChamber-launcher.exe`) |
| Format | `English string = translation` lines | JSON object with `code`, `name`, `strings` |
| Selected by | `[gfx] ui_language` in `ObeliskChamber.ini` | `lang` in `launcher.json` |
| Shipped here | `zh.ini` | `template.json` (an empty starting point) |

`zh.ini` and the launcher's JSON packs are separate features: this folder holds
the in-game table, and the launcher's packs live in its own install folder. A
translation of one does not translate the other.

## Font

Chinese/Japanese/Korean text needs a font that has those glyphs. The runtime
loads the first font it finds from:

1. `[gfx] ui_font` in `ObeliskChamber.ini` (a path to a `.ttf`/`.ttc` font file),
2. `fonts/ui.ttf` next to the binary,
3. `C:\Windows\Fonts\msyh.ttc` (Microsoft YaHei),
4. `C:\Windows\Fonts\simhei.ttf`, then `Deng.ttf`.

Without one of these the menu renders boxes for CJK characters; English
tables need no font setup.

## Ship checklist for a new language

1. Copy `zh.ini` as a starting point or translate from the English keys.
2. Keep the file UTF-8 **without** BOM.
3. Name it after the language code (`de.ini`, `fr.ini`, ...).
4. Test with `[gfx] ui_language = <code>` and confirm the menu after a game
   restart.
