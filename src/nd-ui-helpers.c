/* SPDX-License-Identifier: GPL-3.0-or-later */

#include <glib/gi18n.h>
#include "nd-ui-helpers.h"

const gchar *
nd_pretty_protocol_name (NdSinkProtocol protocol)
{
  switch (protocol)
    {
    case ND_SINK_PROTOCOL_META:
      return _("Meta (Internal)");

    case ND_SINK_PROTOCOL_DUMMY_WFD_P2P:
      return _("Dummy Miracast (Internal)");

    case ND_SINK_PROTOCOL_DUMMY_CC:
      return _("Dummy Chromecast (Internal)");

    case ND_SINK_PROTOCOL_WFD_P2P:
      return _("Miracast (Wi‑Fi Direct)");

    case ND_SINK_PROTOCOL_WFD_MICE:
      return _("Miracast (mDNS)");

    case ND_SINK_PROTOCOL_CC:
      return _("Chromecast");

    case ND_SINK_PROTOCOL_AIRPLAY:
      return _("AirPlay protocol");

    default:
      return _("Unknown");
    }
}

gchar *
nd_format_protocol_abilities (const gint *protocols, gsize n_protocols)
{
  g_autoptr(GString) str = NULL;

  if (!protocols || n_protocols == 0)
    return NULL;

  str = g_string_new (NULL);
  for (gsize i = 0; i < n_protocols; i++)
    {
      if (str->len)
        g_string_append (str, ", ");
      g_string_append (str, nd_pretty_protocol_name ((NdSinkProtocol) protocols[i]));
    }
  return g_string_free (g_steal_pointer (&str), FALSE);
}

gboolean
nd_protocol_lists_equal (const gint *a, gsize na, const gint *b, gsize nb)
{
  if (na != nb)
    return FALSE;

  /* Set comparison: every value in @a must appear in @b (lengths already match,
   * and the daemon does not emit duplicate protocols). */
  for (gsize i = 0; i < na; i++)
    {
      gboolean found = FALSE;
      for (gsize j = 0; j < nb && !found; j++)
        found = (a[i] == b[j]);
      if (!found)
        return FALSE;
    }
  return TRUE;
}

const gchar *
nd_pretty_state_name (NdSinkState state)
{
  if (state == ND_SINK_STATE_DISCONNECTED)
    return _("Available");

  if (state & ND_SINK_STATE_ERROR)
    return _("Error");

  if (state & ND_SINK_STATE_STREAMING)
    return _("Streaming");

  if (state & ND_SINK_STATE_WAIT_STREAMING)
    return _("Starting stream…");

  if (state & ND_SINK_STATE_WAIT_SOCKET)
    return _("Connecting…");

  if (state & ND_SINK_STATE_WAIT_P2P)
    return _("Establishing P2P…");

  if (state & ND_SINK_STATE_ENSURE_FIREWALL)
    return _("Checking firewall…");

  return _("Unknown");
}

/* All WFD CEA, VESA and HH modes; width 0 means "let the sink decide".
 * Interlaced modes are left out: the menu action carries only (width,
 * height, frequency), so each would select and mark its progressive twin.
 */
static const NdResolutionOption resolution_options[] = {
  {    0,    0,  0.0, N_("Auto") },
  { 3840, 2160, 60.0, "3840 × 2160 @ 60Hz" },
  { 3840, 2160, 50.0, "3840 × 2160 @ 50Hz" },
  { 3840, 2160, 30.0, "3840 × 2160 @ 30Hz" },
  { 3840, 2160, 25.0, "3840 × 2160 @ 25Hz" },
  { 3840, 2160, 24.0, "3840 × 2160 @ 24Hz" },
  { 4096, 2160, 60.0, "4096 × 2160 @ 60Hz" },
  { 4096, 2160, 50.0, "4096 × 2160 @ 50Hz" },
  { 4096, 2160, 30.0, "4096 × 2160 @ 30Hz" },
  { 4096, 2160, 25.0, "4096 × 2160 @ 25Hz" },
  { 4096, 2160, 24.0, "4096 × 2160 @ 24Hz" },
  { 1920, 1080, 60.0, "1920 × 1080 @ 60Hz" },
  { 1920, 1080, 50.0, "1920 × 1080 @ 50Hz" },
  { 1920, 1080, 30.0, "1920 × 1080 @ 30Hz" },
  { 1920, 1080, 25.0, "1920 × 1080 @ 25Hz" },
  { 1920, 1080, 24.0, "1920 × 1080 @ 24Hz" },
  { 1280,  720, 60.0, "1280 × 720 @ 60Hz" },
  { 1280,  720, 50.0, "1280 × 720 @ 50Hz" },
  { 1280,  720, 30.0, "1280 × 720 @ 30Hz" },
  { 1280,  720, 25.0, "1280 × 720 @ 25Hz" },
  { 1280,  720, 24.0, "1280 × 720 @ 24Hz" },
  {  720,  576, 50.0, "720 × 576 @ 50Hz" },
  {  720,  480, 60.0, "720 × 480 @ 60Hz" },
  {  640,  480, 60.0, "640 × 480 @ 60Hz" },
  { 2560, 1600, 60.0, "2560 × 1600 @ 60Hz" },
  { 2560, 1600, 30.0, "2560 × 1600 @ 30Hz" },
  { 2560, 1440, 60.0, "2560 × 1440 @ 60Hz" },
  { 2560, 1440, 30.0, "2560 × 1440 @ 30Hz" },
  { 1920, 1200, 30.0, "1920 × 1200 @ 30Hz" },
  { 1680, 1050, 60.0, "1680 × 1050 @ 60Hz" },
  { 1680, 1050, 30.0, "1680 × 1050 @ 30Hz" },
  { 1680, 1024, 30.0, "1680 × 1024 @ 30Hz" },
  { 1600, 1200, 60.0, "1600 × 1200 @ 60Hz" },
  { 1600, 1200, 30.0, "1600 × 1200 @ 30Hz" },
  { 1600,  900, 60.0, "1600 × 900 @ 60Hz" },
  { 1600,  900, 30.0, "1600 × 900 @ 30Hz" },
  { 1440,  900, 60.0, "1440 × 900 @ 60Hz" },
  { 1440,  900, 30.0, "1440 × 900 @ 30Hz" },
  { 1400, 1050, 60.0, "1400 × 1050 @ 60Hz" },
  { 1400, 1050, 30.0, "1400 × 1050 @ 30Hz" },
  { 1366,  768, 60.0, "1366 × 768 @ 60Hz" },
  { 1366,  768, 30.0, "1366 × 768 @ 30Hz" },
  { 1360,  768, 60.0, "1360 × 768 @ 60Hz" },
  { 1360,  768, 30.0, "1360 × 768 @ 30Hz" },
  { 1280, 1024, 60.0, "1280 × 1024 @ 60Hz" },
  { 1280, 1024, 30.0, "1280 × 1024 @ 30Hz" },
  { 1280,  800, 60.0, "1280 × 800 @ 60Hz" },
  { 1280,  800, 30.0, "1280 × 800 @ 30Hz" },
  { 1280,  768, 60.0, "1280 × 768 @ 60Hz" },
  { 1280,  768, 30.0, "1280 × 768 @ 30Hz" },
  { 1152,  864, 60.0, "1152 × 864 @ 60Hz" },
  { 1152,  864, 30.0, "1152 × 864 @ 30Hz" },
  { 1024,  768, 60.0, "1024 × 768 @ 60Hz" },
  { 1024,  768, 30.0, "1024 × 768 @ 30Hz" },
  {  800,  600, 60.0, "800 × 600 @ 60Hz" },
  {  800,  600, 30.0, "800 × 600 @ 30Hz" },
  {  960,  540, 60.0, "960 × 540 @ 60Hz" },
  {  960,  540, 30.0, "960 × 540 @ 30Hz" },
  {  864,  480, 60.0, "864 × 480 @ 60Hz" },
  {  864,  480, 30.0, "864 × 480 @ 30Hz" },
  {  854,  480, 60.0, "854 × 480 @ 60Hz" },
  {  854,  480, 30.0, "854 × 480 @ 30Hz" },
  {  848,  480, 60.0, "848 × 480 @ 60Hz" },
  {  848,  480, 30.0, "848 × 480 @ 30Hz" },
  {  800,  480, 60.0, "800 × 480 @ 60Hz" },
  {  800,  480, 30.0, "800 × 480 @ 30Hz" },
  {  640,  360, 60.0, "640 × 360 @ 60Hz" },
  {  640,  360, 30.0, "640 × 360 @ 30Hz" },
};

const NdResolutionOption *
nd_resolution_options_get (gsize *n_options)
{
  *n_options = G_N_ELEMENTS (resolution_options);
  return resolution_options;
}
