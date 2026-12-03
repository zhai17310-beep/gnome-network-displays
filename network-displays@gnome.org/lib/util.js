// SPDX-License-Identifier: GPL-3.0-or-later

/* Read one key out of a Displays entry.
 *
 * The daemon only puts a key in a display's dictionary when it applies to that
 * display — stream-unit-name exists while it streams, state-name once it has a
 * state — so a missing key is normal and yields @fallback. */
export function unpackKey(display, key, fallback) {
    return display[key]?.deep_unpack() ?? fallback;
}
