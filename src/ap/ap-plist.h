/* ap-plist.h — thin libplist glue for AirPlay protocol binary property lists
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#pragma once

#include <stdint.h>
#include <stddef.h>
#include <plist/plist.h>

void ap_plist_dict_add_uint (plist_t     dict,
                             const char *key,
                             uint64_t    value);
void ap_plist_dict_add_string (plist_t     dict,
                               const char *key,
                               const char *value);
void ap_plist_dict_add_bool (plist_t     dict,
                             const char *key,
                             int         value);
void ap_plist_dict_add_data (plist_t        dict,
                             const char    *key,
                             const uint8_t *data,
                             size_t         len);

/* Serialize @root to a binary plist. On success *out is a malloc'd buffer the
 * caller frees. Returns 0 / -1. */
int ap_plist_to_bin (uint8_t **out,
                     size_t   *out_len,
                     plist_t   root);

/* Parse a binary plist. On success *out is a plist_t the caller frees with
 * plist_free. Returns 0 / -1. */
int ap_plist_from_bin (plist_t       *out,
                       const uint8_t *data,
                       size_t         len);

/* Type-checked reads of a parsed plist (libplist asserts on some mistyped
 * nodes). Item @i of an array, @key of a dictionary: NULL unless @node is one. */
plist_t ap_plist_array_item (plist_t  node,
                             uint32_t i);
uint32_t ap_plist_array_size (plist_t node);
plist_t ap_plist_dict_item (plist_t     node,
                            const char *key);

/* @key of dictionary @node as an unsigned integer. Returns 0 / -1 (missing or
 * not an integer; *out is left alone). */
int ap_plist_dict_get_uint (plist_t     node,
                            const char *key,
                            uint64_t   *out);
