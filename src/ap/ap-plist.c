/* ap-plist.c — libplist helpers for AirPlay protocol binary property lists
 * Implemented from Apple binary property list (bplist00) via libplist — this is pure glue over the libplist API
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>

#include "ap-plist.h"

/*
 * AirPlay protocol control messages travel as Apple binary property lists (the
 * "bplist00" wire format). We only ever build flat dictionaries of scalar
 * leaves on the send side and re-parse a returned dictionary on the receive
 * side, so this file is a deliberately small wrapper around libplist: it hides
 * the node-allocation dance and the malloc'd-buffer / ownership conventions
 * that the rest of the AirPlay protocol code relies on.
 */

/*
 * Attach a freshly created leaf node to @dict under @key.
 *
 * plist_dict_set_item() takes ownership of @leaf, so on the normal path there
 * is nothing to free here. If we were handed nowhere to store the node we
 * release it instead of leaking; a NULL @leaf means the allocation upstream
 * failed and there is simply nothing to attach.
 */
static void
ap_dict_put (plist_t dict, const char *key, plist_t leaf)
{
  if (leaf == NULL)
    return;

  if (dict == NULL || key == NULL)
    {
      plist_free (leaf);
      return;
    }

  plist_dict_set_item (dict, key, leaf);
}

void
ap_plist_dict_add_uint (plist_t dict, const char *key, uint64_t value)
{
  ap_dict_put (dict, key, plist_new_uint (value));
}

void
ap_plist_dict_add_string (plist_t dict, const char *key, const char *value)
{
  /* No string means nothing to record; drop the entry rather than feed
   * plist_new_string() a NULL it does not promise to survive. */
  if (value == NULL)
    return;

  /* libplist copies the string, so a transient @value is fine. */
  ap_dict_put (dict, key, plist_new_string (value));
}

void
ap_plist_dict_add_bool (plist_t dict, const char *key, int value)
{
  /* Normalise to a clean 0/1 for the single-byte bplist boolean. */
  ap_dict_put (dict, key, plist_new_bool (value ? 1 : 0));
}

void
ap_plist_dict_add_data (plist_t dict, const char *key, const uint8_t *data, size_t len)
{
  /* A NULL buffer can only carry zero bytes; keep the length consistent so we
   * never hand libplist a length that points past nothing. */
  if (data == NULL)
    len = 0;

  ap_dict_put (dict, key, plist_new_data ((const char *) data, (uint64_t) len));
}

int
ap_plist_to_bin (uint8_t **out, size_t *out_len, plist_t root)
{
  char *buf = NULL;
  uint32_t buf_len = 0;

  if (out == NULL || out_len == NULL || root == NULL)
    return -1;

  *out = NULL;
  *out_len = 0;

  /* plist_to_bin() hands back a malloc()ed buffer and leaves @root untouched,
   * so @root stays the caller's to free. The call is declared void by older
   * libplist and plist_err_t by newer ones; we deliberately drop the result and
   * decide success from the output pointer alone, which lets this single file
   * build against either vintage. The buffer is ordinary malloc()ed memory, so
   * the caller reclaims it with free(). */
  plist_to_bin (root, &buf, &buf_len);
  if (buf == NULL)
    return -1;

  *out = (uint8_t *) buf;
  *out_len = buf_len;
  return 0;
}

int
ap_plist_from_bin (plist_t *out, const uint8_t *data, size_t len)
{
  plist_t parsed = NULL;

  if (out == NULL)
    return -1;

  *out = NULL;

  /* This payload comes right off the RTSP socket and sits entirely under an
   * attacker's control, so we check it up front instead of trusting it. The
   * libplist parser accepts only a uint32_t length, so reject any size the
   * narrowing cast could not represent. plist_from_bin() flags malformed input
   * by leaving the output node NULL, which we turn into the -1 error return. */
  if (data == NULL || len == 0 || len > UINT32_MAX)
    return -1;

  plist_from_bin ((const char *) data, (uint32_t) len, &parsed);
  if (parsed == NULL)
    return -1;

  /* The parsed node is now the caller's, to be released with plist_free(). */
  *out = parsed;
  return 0;
}

plist_t
ap_plist_array_item (plist_t node, uint32_t i)
{
  if (!node || plist_get_node_type (node) != PLIST_ARRAY ||
      i >= plist_array_get_size (node))
    return NULL;
  return plist_array_get_item (node, i);
}

uint32_t
ap_plist_array_size (plist_t node)
{
  if (!node || plist_get_node_type (node) != PLIST_ARRAY)
    return 0;
  return plist_array_get_size (node);
}

plist_t
ap_plist_dict_item (plist_t node, const char *key)
{
  if (!node || plist_get_node_type (node) != PLIST_DICT)
    return NULL;
  return plist_dict_get_item (node, key);
}

int
ap_plist_dict_get_uint (plist_t node, const char *key, uint64_t *out)
{
  plist_t item = ap_plist_dict_item (node, key);

  if (!item || plist_get_node_type (item) != PLIST_UINT)
    return -1;
  plist_get_uint_val (item, out);
  return 0;
}
