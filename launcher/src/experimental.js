// SPDX-License-Identifier: GPL-3.0-or-later
// Experimental features: the off-by-default switches of runtime/docs/experimental.json, imported at build time, so the launcher's
// Settings > Experimental tab, the Play page's chip and the game's F1 Experimental tab (runtime/src/diag/experimental.cpp) share one list.
// A feature is on when ObeliskChamber.ini holds its key with a value other than its default; turning it off removes the key.
import manifest from '../../runtime/docs/experimental.json';

export const FEATURES = manifest.entries;

const BOOL_ON = ['1', 'true', 'yes', 'on'];
const low = (v) => String(v ?? '').trim().toLowerCase();

/** As the runtime compares (experimental_value_on): booleans and numbers by meaning, text case-insensitively. */
export function valueOn(f, v) {
  if (f.compare === 'bool') return BOOL_ON.includes(low(v)) !== BOOL_ON.includes(low(f.default));
  if (f.compare === 'number') {
    const s = low(v);
    const x = s === '' ? NaN : Number(s);
    if (s === '') return false;                   // empty: the runtime reads the default, so it is off
    if (Number.isNaN(x)) return s !== low(f.default);   // a word (split_submit_ms = auto): on unless it is the default
    return x !== Number(f.default);
  }
  return low(v) !== low(f.default);
}

/** `game`: read_settings' ObeliskChamber.ini map ("section.key" in lower case -> value). */
export const valueOf = (f, game) => game[`${f.section}.${f.key}`.toLowerCase()];
export const isOn = (f, game) => {
  const v = valueOf(f, game);
  return v !== undefined && valueOn(f, v);
};
export const countOn = (game) => FEATURES.filter((f) => isOn(f, game || {})).length;

/** The entry's text in `lang`, English for what that language leaves out. */
export const textOf = (f, lang) => ({ ...f.text.en, ...((f.text && f.text[lang]) || {}) });
