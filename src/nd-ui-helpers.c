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
      return _("Miracast (Direct)");

    case ND_SINK_PROTOCOL_WFD_MICE:
      return _("Miracast (Network)");

    case ND_SINK_PROTOCOL_CC:
      return _("Chromecast");

    case ND_SINK_PROTOCOL_AIRPLAY:
      return _("AirPlay protocol");

    default:
      return C_("protocol", "Unknown");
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
    return _("Connecting directly…");

  if (state & ND_SINK_STATE_ENSURE_FIREWALL)
    return _("Checking firewall…");

  return C_("state", "Unknown");
}

/* All distinct display SIZES the sink may be asked for; width 0 means "let the
 * sink decide". Frame rate is a separate choice (see framerate_options), so a
 * size appears exactly once no matter how many rates its WFD table entries list.
 *
 * The single automatic entry and a short list of the most common sizes (with
 * friendly labels) lead; the remaining sizes (technical "W × H" labels) follow
 * in the ND_RESOLUTION_GROUP_MORE tail. nd_resolution_menu_new() lays these
 * three groups out as a section, a section and a submenu. The frequency field is
 * unused for sizes (kept 0), so the shared NdResolutionOption struct still fits. */
static const NdResolutionOption resolution_options[] = {
  {    0,    0, 0.0, N_("Automatic"),  ND_RESOLUTION_GROUP_AUTOMATIC },

  { 3840, 2160, 0.0, N_("2160p (4K)"), ND_RESOLUTION_GROUP_COMMON },
  { 2560, 1440, 0.0, N_("1440p"),      ND_RESOLUTION_GROUP_COMMON },
  { 1920, 1080, 0.0, N_("1080p"),      ND_RESOLUTION_GROUP_COMMON },
  { 1280,  720, 0.0, N_("720p"),       ND_RESOLUTION_GROUP_COMMON },

  { 4096, 2160, 0.0, "4096 × 2160", ND_RESOLUTION_GROUP_MORE },
  { 2560, 1600, 0.0, "2560 × 1600", ND_RESOLUTION_GROUP_MORE },
  { 1920, 1200, 0.0, "1920 × 1200", ND_RESOLUTION_GROUP_MORE },
  { 1680, 1050, 0.0, "1680 × 1050", ND_RESOLUTION_GROUP_MORE },
  { 1680, 1024, 0.0, "1680 × 1024", ND_RESOLUTION_GROUP_MORE },
  { 1600, 1200, 0.0, "1600 × 1200", ND_RESOLUTION_GROUP_MORE },
  { 1600,  900, 0.0, "1600 × 900",  ND_RESOLUTION_GROUP_MORE },
  { 1440,  900, 0.0, "1440 × 900",  ND_RESOLUTION_GROUP_MORE },
  { 1400, 1050, 0.0, "1400 × 1050", ND_RESOLUTION_GROUP_MORE },
  { 1366,  768, 0.0, "1366 × 768",  ND_RESOLUTION_GROUP_MORE },
  { 1360,  768, 0.0, "1360 × 768",  ND_RESOLUTION_GROUP_MORE },
  { 1280, 1024, 0.0, "1280 × 1024", ND_RESOLUTION_GROUP_MORE },
  { 1280,  800, 0.0, "1280 × 800",  ND_RESOLUTION_GROUP_MORE },
  { 1280,  768, 0.0, "1280 × 768",  ND_RESOLUTION_GROUP_MORE },
  { 1152,  864, 0.0, "1152 × 864",  ND_RESOLUTION_GROUP_MORE },
  { 1024,  768, 0.0, "1024 × 768",  ND_RESOLUTION_GROUP_MORE },
  {  960,  540, 0.0, "960 × 540",   ND_RESOLUTION_GROUP_MORE },
  {  864,  480, 0.0, "864 × 480",   ND_RESOLUTION_GROUP_MORE },
  {  854,  480, 0.0, "854 × 480",   ND_RESOLUTION_GROUP_MORE },
  {  848,  480, 0.0, "848 × 480",   ND_RESOLUTION_GROUP_MORE },
  {  800,  600, 0.0, "800 × 600",   ND_RESOLUTION_GROUP_MORE },
  {  800,  480, 0.0, "800 × 480",   ND_RESOLUTION_GROUP_MORE },
  {  720,  576, 0.0, "720 × 576",   ND_RESOLUTION_GROUP_MORE },
  {  720,  480, 0.0, "720 × 480",   ND_RESOLUTION_GROUP_MORE },
  {  640,  480, 0.0, "640 × 480",   ND_RESOLUTION_GROUP_MORE },
  {  640,  360, 0.0, "640 × 360",   ND_RESOLUTION_GROUP_MORE },
};

/* The frame rates offered in their own menu. 0 = automatic: the receiver's own
 * rate where it reports one (a Miracast sink's native mode), else 30 Hz. A rate
 * is only a request: an unrepresentable (size, rate) pair is snapped to a legal
 * WFD mode at selection time. */
typedef struct
{
  gdouble     frequency;   /* 0 = automatic */
  const char *label;
} NdFramerateOption;

static const NdFramerateOption framerate_options[] = {
  {  0.0, N_("Automatic") },
  { 24.0, N_("24 Hz") },
  { 25.0, N_("25 Hz") },
  { 30.0, N_("30 Hz") },
  { 50.0, N_("50 Hz") },
  { 60.0, N_("60 Hz") },
};

const NdResolutionOption *
nd_resolution_options_get (gsize *n_options)
{
  *n_options = G_N_ELEMENTS (resolution_options);
  return resolution_options;
}

/* Build one resolution (size) item, marking it with a trailing check when it is
 * the current selection. Friendly common and automatic labels are marked with
 * N_() in the table above; the technical "W × H" labels pass through unchanged. */
static GMenuItem *
nd_resolution_item_new (const NdResolutionOption *opt,
                        const gchar              *uuid,
                        gboolean                  selected)
{
  const gchar *base = _(opt->label);
  g_autofree gchar *label = selected ? g_strdup_printf ("%s ✓", base) :
                            g_strdup (base);
  GMenuItem *item = g_menu_item_new (label, NULL);

  g_menu_item_set_action_and_target_value (item, "win.set-resolution",
                                           g_variant_new ("(suu)", uuid,
                                                          opt->width,
                                                          opt->height));
  return item;
}

GMenu *
nd_resolution_menu_new (const gchar *uuid,
                        guint        width,
                        guint        height)
{
  g_autoptr(GMenu) menu = g_menu_new ();
  g_autoptr(GMenu) common = g_menu_new ();
  g_autoptr(GMenu) more = g_menu_new ();
  g_autoptr(GMenuItem) automatic = NULL;
  gboolean more_selected = FALSE;
  g_autofree gchar *more_label = NULL;
  gsize n_options = 0;
  const NdResolutionOption *options = nd_resolution_options_get (&n_options);

  for (gsize i = 0; i < n_options; i++)
    {
      const NdResolutionOption *opt = &options[i];
      gboolean selected = (width == opt->width && height == opt->height);
      g_autoptr(GMenuItem) item = nd_resolution_item_new (opt, uuid, selected);

      switch (opt->group)
        {
        case ND_RESOLUTION_GROUP_AUTOMATIC:
          g_set_object (&automatic, item);
          break;

        case ND_RESOLUTION_GROUP_COMMON:
          g_menu_append_item (common, item);
          break;

        case ND_RESOLUTION_GROUP_MORE:
        default:
          g_menu_append_item (more, item);
          more_selected |= selected;
          break;
        }
    }

  /* The "Automatic" entry in its own leading section. */
  if (automatic != NULL)
    {
      g_autoptr(GMenu) automatic_section = g_menu_new ();

      g_menu_append_item (automatic_section, automatic);
      g_menu_append_section (menu, NULL, G_MENU_MODEL (automatic_section));
    }

  /* The common resolutions, flat, in their own section. */
  g_menu_append_section (menu, NULL, G_MENU_MODEL (common));

  /* Everything else behind a submenu; when the current selection lives there,
   * mark the submenu itself so the choice stays visible from the top level.
   * (GtkPopoverMenu scrolls tall submenus in its own scrolled window.) */
  more_label = more_selected ? g_strdup_printf ("%s ✓", _("More Resolutions")) :
               g_strdup (_("More Resolutions"));
  g_menu_append_submenu (menu, more_label, G_MENU_MODEL (more));

  return g_steal_pointer (&menu);
}

/* The frame-rate chooser: "Automatic" in its own leading section, then the
 * explicit rates. The entry matching @frequency (0 = automatic) is checked.
 * The "win.set-framerate" target is (uuid, frequency); the handler keeps the
 * display's chosen size, so rate and size are set independently. Transfer full. */
GMenu *
nd_framerate_menu_new (const gchar *uuid,
                       gdouble      frequency)
{
  g_autoptr(GMenu) menu = g_menu_new ();
  g_autoptr(GMenu) automatic_section = g_menu_new ();
  g_autoptr(GMenu) rates = g_menu_new ();

  for (gsize i = 0; i < G_N_ELEMENTS (framerate_options); i++)
    {
      const NdFramerateOption *opt = &framerate_options[i];
      gboolean selected = ((gint) frequency == (gint) opt->frequency);
      const gchar *base = _(opt->label);
      g_autofree gchar *label = selected ? g_strdup_printf ("%s ✓", base) :
                                g_strdup (base);
      g_autoptr(GMenuItem) item = g_menu_item_new (label, NULL);

      g_menu_item_set_action_and_target_value (item, "win.set-framerate",
                                               g_variant_new ("(sd)", uuid,
                                                              opt->frequency));

      if (opt->frequency == 0.0)
        g_menu_append_item (automatic_section, item);
      else
        g_menu_append_item (rates, item);
    }

  g_menu_append_section (menu, NULL, G_MENU_MODEL (automatic_section));
  g_menu_append_section (menu, NULL, G_MENU_MODEL (rates));

  return g_steal_pointer (&menu);
}

/* The label for the currently selected size, to show on the settings row itself
* (the same wording the menu uses). "Automatic" for 0×0; a plain "W × H" for a
* size absent from the table (should not arise from the menu). Transfer full. */
static gchar *
nd_resolution_current_label (guint width, guint height)
{
  gsize n = 0;
  const NdResolutionOption *opts = nd_resolution_options_get (&n);

  for (gsize i = 0; i < n; i++)
    if (opts[i].width == width && opts[i].height == height)
      return g_strdup (_(opts[i].label));

  if (width == 0 || height == 0)
    return g_strdup (_("Automatic"));

  return g_strdup_printf ("%u × %u", width, height);
}

/* The label for the currently selected frame rate, to show on the settings row.
 * "Automatic" for 0; a plain "N Hz" for a rate absent from the table.
 * Transfer full. */
static gchar *
nd_framerate_current_label (gdouble frequency)
{
  for (gsize i = 0; i < G_N_ELEMENTS (framerate_options); i++)
    if ((gint) frequency == (gint) framerate_options[i].frequency)
      return g_strdup (_(framerate_options[i].label));

  if (frequency <= 0.0)
    return g_strdup (_("Automatic"));

  return g_strdup_printf ("%.0f Hz", frequency);
}

/* ------------------------------------------------------------
 * The shared per-display settings dialog
 * ------------------------------------------------------------ */

/* The dialog's state, on the dialog. */
#define ND_SETTINGS_DATA_KEY "nd-settings-data"

typedef struct
{
  GtkMenuButton *resolution_button;         /* borrowed from the dialog */
  GtkMenuButton *framerate_button;          /* borrowed from the dialog */
  AdwComboRow   *protocol_row;              /* borrowed: the single override chooser */

  GArray        *protocols;                 /* NdProtocolEntry offered; combo index i+1 -> [i] */
  gchar         *signature;                 /* of the last-built protocol model, to skip no-op rebuilds */
  gchar         *video_signature;           /* of the last-built resolution/frame-rate menus */
  gboolean       updating;                  /* set while we set :selected, so the handler does
                                               not treat our own change as the user's */
  gboolean       in_override_cb;            /* set while dispatching a user override pick, so a
                                               synchronous rebuild does not re-seed the combo
                                               out from under the list-view still activating it */

  NdProtocolOverrideFunc on_override;
  gpointer               user_data;         /* borrowed: the caller outlives the dialog */
} NdSettingsData;

static void
nd_settings_data_free (gpointer user_data)
{
  NdSettingsData *data = user_data;

  g_clear_pointer (&data->protocols, g_array_unref);
  g_clear_pointer (&data->signature, g_free);
  g_clear_pointer (&data->video_signature, g_free);
  g_free (data);
}

/* The status word shown under the chooser for the protocol at combo index
 * @selected (0 = Automatic). Transfer none. */
static const gchar *
nd_settings_override_status (NdSettingsData *data, guint selected)
{
  const NdProtocolEntry *e;

  if (selected == 0 || selected > data->protocols->len)
    return _("Follows the global protocol order");

  e = &g_array_index (data->protocols, NdProtocolEntry, selected - 1);

  if (e->discovered && !e->unproven)
    return _("Discovered");

  /* Discovered-but-unproven, or a protocol being forced onto a known address. */
  if (e->discovered || e->forcible)
    return _("Selected — not yet confirmed");

  /* Enabled and preferred, but not present (e.g. Miracast P2P not found yet):
   * the pick is remembered and used once the display announces it. */
  return _("Not detected");
}

/* The dropdown label for @e: the protocol name plus a marker of where it stands,
 * so detected, forced and not-detected protocols are told apart at a glance.
 * Transfer full. */
static gchar *
nd_settings_protocol_label (const NdProtocolEntry *e)
{
  const gchar *name = nd_pretty_protocol_name ((NdSinkProtocol) e->protocol);

  /* A dash, not parentheses: a protocol name may itself be parenthesised
   * ("Miracast (P2P)"), and a second bracket reads badly. */
  if (e->discovered && !e->unproven)
    return g_strdup_printf (_("%s — detected"), name);
  if (e->discovered)                    /* forced, awaiting a successful stream */
    return g_strdup_printf (_("%s — selected"), name);
  if (e->forcible)                      /* not detected, but selecting forces it */
    return g_strdup_printf (_("%s — try anyway"), name);
  return g_strdup_printf (_("%s — not detected"), name);
}

/* The user picked an entry in the override chooser. Index 0 is Automatic
 * (protocol -1); the rest map to the offered protocols. */
static void
nd_settings_override_selected_cb (AdwComboRow *row,
                                  GParamSpec  *pspec,
                                  gpointer     user_data)
{
  NdSettingsData *data = user_data;
  guint selected;
  gint protocol;

  /* Our own set_selected(): not a user choice. */
  if (data->updating)
    return;

  selected = adw_combo_row_get_selected (row);
  if (selected == 0 || selected > data->protocols->len)
    protocol = -1;
  else
    protocol = g_array_index (data->protocols, NdProtocolEntry, selected - 1).protocol;

  adw_action_row_set_subtitle (ADW_ACTION_ROW (row),
                               nd_settings_override_status (data, selected));

  /* on_override applies the pick synchronously — in the client that activates a
   * D-Bus action whose handler rebuilds this very dialog, re-entering
   * nd_settings_apply(). Guard so that rebuild does not swap the combo's model
   * while its GtkListView is still mid-activation (a use-after-free of the list
   * item — the crash on selecting an override). */
  if (data->on_override != NULL)
    {
      data->in_override_cb = TRUE;
      data->on_override (protocol, data->user_data);
      data->in_override_cb = FALSE;
    }
}

/* The one place the dialog's changing parts are filled in: @force rebuilds even
 * when nothing changed (that is how present() seeds it). */
static void
nd_settings_apply (NdSettingsData        *data,
                   GtkWidget             *dialog,
                   const gchar           *display_name,
                   GMenuModel            *resolution_menu,
                   GMenuModel            *framerate_menu,
                   guint                  width,
                   guint                  height,
                   gdouble                frequency,
                   const NdProtocolEntry *protocols,
                   gsize                  n_protocols,
                   gint                   current_override,
                   gboolean               force)
{
  g_autoptr(GString) sig = NULL;
  g_autoptr(GtkStringList) model = NULL;
  g_autofree gchar *video_sig = NULL;
  guint selected_index = 0;

  /* Re-entered from the user's own override selection (see the guard in
   * nd_settings_override_selected_cb): the combo already shows the pick, and
   * re-seeding its model here would free the list item the combo is still
   * activating. Skip; the daemon's echo of the applied protocol refreshes the
   * labels on the next, non-re-entrant update. */
  if (data->in_override_cb)
    return;

  /* A display can rename itself while the dialog is open. */
  if (display_name != NULL && *display_name != '\0')
    adw_dialog_set_title (ADW_DIALOG (dialog), display_name);

  /* Show the current video picks on the rows themselves and in the menus, but
  * only when they actually changed: replacing a menu model closes an open
  * resolution or frame-rate popover, so an unrelated refresh (a protocol
  * discovered, streaming state, discovery toggled) must not touch them. The
  * two menus are built solely from the size and rate (and the fixed uuid). */
  video_sig = g_strdup_printf ("%ux%u@%d", width, height, (gint) frequency);
  if (force || data->video_signature == NULL ||
      !g_str_equal (video_sig, data->video_signature))
    {
      g_clear_pointer (&data->video_signature, g_free);
      data->video_signature = g_strdup (video_sig);

      if (data->resolution_button != NULL)
        {
          g_autofree gchar *label = nd_resolution_current_label (width, height);
          gtk_menu_button_set_menu_model (data->resolution_button, resolution_menu);
          gtk_menu_button_set_label (data->resolution_button, label);
        }

      if (data->framerate_button != NULL)
        {
          g_autofree gchar *label = nd_framerate_current_label (frequency);
          gtk_menu_button_set_menu_model (data->framerate_button, framerate_menu);
          gtk_menu_button_set_label (data->framerate_button, label);
        }
    }

  /* Skip a no-op rebuild so a periodic refresh does not close an open popover:
   * the signature folds in the offered protocols, their status and the override. */
  sig = g_string_new (NULL);
  g_string_append_printf (sig, "o:%d", current_override);
  for (gsize i = 0; i < n_protocols; i++)
    g_string_append_printf (sig, "|%d:%d%d%d", protocols[i].protocol,
                            protocols[i].discovered, protocols[i].unproven,
                            protocols[i].forcible);

  if (!force && data->signature != NULL && g_str_equal (sig->str, data->signature))
    return;

  g_clear_pointer (&data->signature, g_free);
  data->signature = g_strdup (sig->str);

  /* Remember the offered protocols (combo index i+1 -> protocols[i]). */
  g_array_set_size (data->protocols, 0);
  if (protocols != NULL && n_protocols > 0)
    g_array_append_vals (data->protocols, protocols, n_protocols);

  /* Automatic, then one entry per offered protocol, each tagged detected /
   * forced / force / not-detected so the state is clear while browsing. */
  model = gtk_string_list_new (NULL);
  gtk_string_list_append (model, _("Automatic"));
  for (gsize i = 0; i < n_protocols; i++)
    {
      g_autofree gchar *label = nd_settings_protocol_label (&protocols[i]);

      gtk_string_list_append (model, label);

      if (current_override == protocols[i].protocol)
        selected_index = (guint) (i + 1);
    }

  /* An override the display no longer offers (e.g. it was forced, then went
   * offline) would otherwise show as "Automatic" and could not be cleared from
   * the dialog. List it too, so it reads as the active pick and choosing
   * Automatic clears it. */
  if (current_override >= 0 && selected_index == 0)
    {
      NdProtocolEntry extra = { current_override, FALSE, FALSE, FALSE };
      g_autofree gchar *label = nd_settings_protocol_label (&extra);

      g_array_append_val (data->protocols, extra);
      gtk_string_list_append (model, label);
      selected_index = data->protocols->len;   /* combo index = array length (1-based) */
    }

  data->updating = TRUE;
  adw_combo_row_set_model (data->protocol_row, G_LIST_MODEL (model));
  adw_combo_row_set_selected (data->protocol_row, selected_index);
  data->updating = FALSE;

  adw_action_row_set_subtitle (ADW_ACTION_ROW (data->protocol_row),
                               nd_settings_override_status (data, selected_index));
}

/* The dropdown list items must not ellipsize, so the popover widens to show a
 * full "Miracast (P2P) — not detected" instead of clipping it. (The collapsed
 * row keeps AdwComboRow's default factory, which may ellipsize the one selected
 * value if the dialog is narrow.) */
static void
nd_settings_combo_setup_cb (GtkSignalListItemFactory *factory,
                            GtkListItem              *item,
                            gpointer                  user_data)
{
  GtkWidget *label = gtk_label_new (NULL);

  gtk_label_set_xalign (GTK_LABEL (label), 0.0);
  gtk_label_set_ellipsize (GTK_LABEL (label), PANGO_ELLIPSIZE_NONE);
  gtk_list_item_set_child (item, label);
}

static void
nd_settings_combo_bind_cb (GtkSignalListItemFactory *factory,
                           GtkListItem              *item,
                           gpointer                  user_data)
{
  GtkWidget *label = gtk_list_item_get_child (item);
  GtkStringObject *obj = gtk_list_item_get_item (item);

  gtk_label_set_label (GTK_LABEL (label), gtk_string_object_get_string (obj));
}

/* One row: a label and the menu button that opens @menu. */
static AdwActionRow *
settings_row_new (const gchar *title, GtkMenuButton **out_button)
{
  AdwActionRow *row = ADW_ACTION_ROW (adw_action_row_new ());
  GtkMenuButton *button = GTK_MENU_BUTTON (gtk_menu_button_new ());

  adw_preferences_row_set_title (ADW_PREFERENCES_ROW (row), title);
  adw_preferences_row_set_use_markup (ADW_PREFERENCES_ROW (row), FALSE);
  adw_preferences_row_set_use_underline (ADW_PREFERENCES_ROW (row), TRUE);

  /* The button carries the current value as its label; keep the dropdown arrow
   * beside it so the row still reads as a chooser. */
  gtk_widget_add_css_class (GTK_WIDGET (button), "flat");
  gtk_widget_set_valign (GTK_WIDGET (button), GTK_ALIGN_CENTER);
  gtk_menu_button_set_always_show_arrow (button, TRUE);
  adw_action_row_add_suffix (row, GTK_WIDGET (button));
  adw_action_row_set_activatable_widget (row, GTK_WIDGET (button));

  *out_button = button;
  return row;
}

void
nd_display_settings_dialog_update (GtkWidget             *dialog,
                                   const gchar           *display_name,
                                   GMenuModel            *resolution_menu,
                                   GMenuModel            *framerate_menu,
                                   guint                  width,
                                   guint                  height,
                                   gdouble                frequency,
                                   const NdProtocolEntry *protocols,
                                   gsize                  n_protocols,
                                   gint                   current_override)
{
  NdSettingsData *data;

  if (dialog == NULL)
    return;

  data = g_object_get_data (G_OBJECT (dialog), ND_SETTINGS_DATA_KEY);
  if (data == NULL)
    return;

  nd_settings_apply (data, dialog, display_name, resolution_menu, framerate_menu,
                     width, height, frequency,
                     protocols, n_protocols, current_override, FALSE);
}

GtkWidget *
nd_display_settings_dialog_present (GtkWidget             *parent,
                                    const gchar           *display_name,
                                    GMenuModel            *resolution_menu,
                                    GMenuModel            *framerate_menu,
                                    guint                  width,
                                    guint                  height,
                                    gdouble                frequency,
                                    const NdProtocolEntry *protocols,
                                    gsize                  n_protocols,
                                    gint                   current_override,
                                    NdProtocolOverrideFunc on_override,
                                    gpointer               user_data)
{
  AdwDialog *dialog;
  AdwPreferencesPage *page;
  AdwPreferencesGroup *video_group;
  AdwPreferencesGroup *protocol_group;
  AdwActionRow *resolution_row;
  AdwActionRow *framerate_row;
  GtkMenuButton *resolution_button = NULL;
  GtkMenuButton *framerate_button = NULL;
  AdwComboRow *protocol_row;
  NdSettingsData *data;

  g_return_val_if_fail (GTK_IS_WIDGET (parent), NULL);

  dialog = ADW_DIALOG (adw_preferences_dialog_new ());
  adw_dialog_set_title (dialog, (display_name && *display_name) ?
                        display_name : _("Display Settings"));

  page = ADW_PREFERENCES_PAGE (adw_preferences_page_new ());

  /* Video: resolution and frame rate, chosen independently. */
  video_group = ADW_PREFERENCES_GROUP (adw_preferences_group_new ());
  adw_preferences_group_set_title (video_group, _("Video"));
  adw_preferences_group_set_description (video_group,
                                         _("Automatic follows what the display negotiates. "
                                           "Changes apply the next time you connect"));

  resolution_row = settings_row_new (_("_Resolution"), &resolution_button);
  adw_preferences_group_add (video_group, GTK_WIDGET (resolution_row));

  framerate_row = settings_row_new (_("_Frame Rate"), &framerate_button);
  adw_preferences_group_add (video_group, GTK_WIDGET (framerate_row));

  adw_preferences_page_add (page, video_group);

  /* Streaming protocol: a single per-display override. Automatic follows the
   * global protocol order set in Preferences; forcing a not-yet-detected
   * protocol is folded into the same chooser. */
  protocol_group = ADW_PREFERENCES_GROUP (adw_preferences_group_new ());
  adw_preferences_group_set_title (protocol_group, _("Streaming Protocol"));
  adw_preferences_group_set_description (protocol_group,
                                         _("Automatic follows the global protocol order"));

  protocol_row = ADW_COMBO_ROW (adw_combo_row_new ());
  adw_preferences_row_set_title (ADW_PREFERENCES_ROW (protocol_row), _("_Protocol"));
  adw_preferences_row_set_use_underline (ADW_PREFERENCES_ROW (protocol_row), TRUE);
  adw_preferences_row_set_use_markup (ADW_PREFERENCES_ROW (protocol_row), FALSE);
  {
    GtkListItemFactory *factory = gtk_signal_list_item_factory_new ();

    g_signal_connect (factory, "setup", G_CALLBACK (nd_settings_combo_setup_cb), NULL);
    g_signal_connect (factory, "bind", G_CALLBACK (nd_settings_combo_bind_cb), NULL);
    adw_combo_row_set_list_factory (protocol_row, factory);
    g_object_unref (factory);
  }
  adw_preferences_group_add (protocol_group, GTK_WIDGET (protocol_row));
  adw_preferences_page_add (page, protocol_group);

  adw_preferences_dialog_add (ADW_PREFERENCES_DIALOG (dialog), page);

  data = g_new0 (NdSettingsData, 1);
  data->resolution_button = resolution_button;
  data->framerate_button = framerate_button;
  data->protocol_row = protocol_row;
  data->protocols = g_array_new (FALSE, FALSE, sizeof (NdProtocolEntry));
  data->on_override = on_override;
  data->user_data = user_data;

  g_signal_connect (protocol_row, "notify::selected",
                    G_CALLBACK (nd_settings_override_selected_cb), data);

  g_object_set_data_full (G_OBJECT (dialog), ND_SETTINGS_DATA_KEY,
                          data, nd_settings_data_free);

  nd_settings_apply (data, GTK_WIDGET (dialog), display_name, resolution_menu,
                     framerate_menu, width, height, frequency,
                     protocols, n_protocols, current_override, TRUE);

  adw_dialog_present (dialog, parent);

  return GTK_WIDGET (dialog);
}
/* ------------------------------------------------------------
 * NdProtocolOrderEditor: the global drag-to-reorder priority list
 * ------------------------------------------------------------ */

/* The protocol a row stands for (a plain gint), and drag bookkeeping. */
#define ND_ORDER_ROW_PROTOCOL_KEY "nd-order-row-protocol"
#define ND_ORDER_ROW_SWITCH_KEY "nd-order-row-switch"
#define ND_ORDER_HOTSPOT_X_KEY "nd-order-hotspot-x"
#define ND_ORDER_HOTSPOT_Y_KEY "nd-order-hotspot-y"
#define ND_ORDER_DATA_KEY "nd-order-data"

#define ND_ORDER_CSS_DRAGGING "nd-dragging"
#define ND_ORDER_CSS_DROP_ABOVE "nd-drop-above"
#define ND_ORDER_CSS_DROP_BELOW "nd-drop-below"

static const char order_css[] =
  ".nd-order-row.nd-dragging { opacity: 0.5; }"
  ".nd-order-row.nd-drop-above { box-shadow: inset 0 3px alpha(currentcolor, 0.7); }"
  ".nd-order-row.nd-drop-below { box-shadow: inset 0 -3px alpha(currentcolor, 0.7); }";

typedef struct
{
  GtkListBox *list;                  /* borrowed */
  GtkWidget  *restore_row;           /* borrowed; NULL when already at default */
  GArray     *order;                 /* gint, the current order (all protocols) */
  GArray     *default_order;         /* gint, the built-in order */

  gboolean    drag_active;
  GtkWidget  *dragged_row;           /* strong ref held for the drag */
  gboolean    updating;              /* set while we seed a switch, so it does
                                        not treat our own change as the user's */

  NdProtocolOrderFunc   on_changed;
  NdProtocolEnabledFunc enabled_fn;  /* NULL = no enable switches */
  NdProtocolToggledFunc on_toggled;  /* NULL = no enable switches */
  gpointer              user_data;   /* borrowed */
} NdOrderEditor;

static void
nd_order_editor_free (gpointer data)
{
  NdOrderEditor *ed = data;

  g_clear_object (&ed->dragged_row);
  g_clear_pointer (&ed->order, g_array_unref);
  g_clear_pointer (&ed->default_order, g_array_unref);
  g_free (ed);
}

static void
nd_order_ensure_css (void)
{
  static gsize initialized = 0;
  GdkDisplay *display = gdk_display_get_default ();

  if (display == NULL)
    return;

  if (g_once_init_enter (&initialized))
    {
      g_autoptr(GtkCssProvider) provider = gtk_css_provider_new ();

      gtk_css_provider_load_from_string (provider, order_css);
      gtk_style_context_add_provider_for_display (display,
                                                  GTK_STYLE_PROVIDER (provider),
                                                  GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
      g_once_init_leave (&initialized, 1);
    }
}

static gboolean
nd_order_is_default (NdOrderEditor *ed)
{
  return ed->order->len == ed->default_order->len &&
         (ed->order->len == 0 ||
          memcmp (ed->order->data, ed->default_order->data,
                  ed->order->len * sizeof (gint)) == 0);
}

/* Read the rows into ed->order and hand it to the caller; keep the restore row's
 * sensitivity in step. */
static void
nd_order_changed (NdOrderEditor *ed)
{
  g_array_set_size (ed->order, 0);

  for (GtkWidget *child = gtk_widget_get_first_child (GTK_WIDGET (ed->list));
       child != NULL;
       child = gtk_widget_get_next_sibling (child))
    {
      gpointer p = g_object_get_data (G_OBJECT (child), ND_ORDER_ROW_PROTOCOL_KEY);
      gint protocol;

      if (p == NULL)   /* the restore row */
        continue;

      protocol = GPOINTER_TO_INT (p);
      g_array_append_val (ed->order, protocol);
    }

  if (ed->restore_row != NULL)
    gtk_widget_set_sensitive (ed->restore_row, !nd_order_is_default (ed));

  if (ed->on_changed != NULL)
    ed->on_changed ((const gint *) ed->order->data, ed->order->len, ed->user_data);
}

static void
nd_order_row_clear_highlight (GtkWidget *row)
{
  gtk_widget_remove_css_class (row, ND_ORDER_CSS_DROP_ABOVE);
  gtk_widget_remove_css_class (row, ND_ORDER_CSS_DROP_BELOW);
}

static GdkContentProvider *
nd_order_drag_prepare_cb (GtkDragSource *source, double x, double y, gpointer user_data)
{
  GtkWidget *row = gtk_event_controller_get_widget (GTK_EVENT_CONTROLLER (source));

  g_object_set_data (G_OBJECT (source), ND_ORDER_HOTSPOT_X_KEY, GINT_TO_POINTER ((gint) x));
  g_object_set_data (G_OBJECT (source), ND_ORDER_HOTSPOT_Y_KEY, GINT_TO_POINTER ((gint) y));

  return gdk_content_provider_new_typed (G_TYPE_POINTER, row);
}

static void
nd_order_drag_begin_cb (GtkDragSource *source, GdkDrag *drag, gpointer user_data)
{
  NdOrderEditor *ed = user_data;
  GtkWidget *row = gtk_event_controller_get_widget (GTK_EVENT_CONTROLLER (source));

  g_autoptr(GdkPaintable) paintable = gtk_widget_paintable_new (row);
  gint x = GPOINTER_TO_INT (g_object_get_data (G_OBJECT (source), ND_ORDER_HOTSPOT_X_KEY));
  gint y = GPOINTER_TO_INT (g_object_get_data (G_OBJECT (source), ND_ORDER_HOTSPOT_Y_KEY));

  ed->drag_active = TRUE;
  g_set_object (&ed->dragged_row, row);

  gtk_drag_source_set_icon (source, paintable, x, y);
  gtk_widget_add_css_class (row, ND_ORDER_CSS_DRAGGING);
}

static void
nd_order_drag_finished (NdOrderEditor *ed, GtkWidget *row)
{
  gtk_widget_remove_css_class (row, ND_ORDER_CSS_DRAGGING);
  ed->drag_active = FALSE;
  g_clear_object (&ed->dragged_row);
}

static void
nd_order_drag_end_cb (GtkDragSource *source, GdkDrag *drag, gboolean delete_data, gpointer user_data)
{
  nd_order_drag_finished (user_data, gtk_event_controller_get_widget (GTK_EVENT_CONTROLLER (source)));
}

static gboolean
nd_order_drag_cancel_cb (GtkDragSource *source, GdkDrag *drag, GdkDragCancelReason reason, gpointer user_data)
{
  nd_order_drag_finished (user_data, gtk_event_controller_get_widget (GTK_EVENT_CONTROLLER (source)));
  return FALSE;
}

static GdkDragAction
nd_order_drop_motion_cb (GtkDropTarget *target, double x, double y, gpointer user_data)
{
  GtkWidget *row = gtk_event_controller_get_widget (GTK_EVENT_CONTROLLER (target));
  gboolean after = (y > gtk_widget_get_height (row) / 2.0);

  gtk_widget_remove_css_class (row, after ? ND_ORDER_CSS_DROP_ABOVE : ND_ORDER_CSS_DROP_BELOW);
  gtk_widget_add_css_class (row, after ? ND_ORDER_CSS_DROP_BELOW : ND_ORDER_CSS_DROP_ABOVE);
  return GDK_ACTION_MOVE;
}

static void
nd_order_drop_leave_cb (GtkDropTarget *target, gpointer user_data)
{
  nd_order_row_clear_highlight (gtk_event_controller_get_widget (GTK_EVENT_CONTROLLER (target)));
}

static gboolean
nd_order_drop_cb (GtkDropTarget *target, const GValue *value, double x, double y, gpointer user_data)
{
  NdOrderEditor *ed = user_data;
  GtkWidget *dest = gtk_event_controller_get_widget (GTK_EVENT_CONTROLLER (target));
  GtkWidget *source;
  gint src_index, dest_index, new_index, n_rows;
  gboolean after;

  nd_order_row_clear_highlight (dest);

  if (!G_VALUE_HOLDS_POINTER (value))
    return FALSE;

  source = g_value_get_pointer (value);

  /* Trust only one of our own rows (another editor offers the same type). */
  if (source == NULL ||
      !GTK_IS_LIST_BOX_ROW (source) ||
      gtk_widget_get_parent (source) != GTK_WIDGET (ed->list) ||
      g_object_get_data (G_OBJECT (source), ND_ORDER_ROW_PROTOCOL_KEY) == NULL)
    return FALSE;

  if (source == dest)
    return TRUE;

  n_rows = (gint) ed->order->len;
  src_index = gtk_list_box_row_get_index (GTK_LIST_BOX_ROW (source));
  dest_index = gtk_list_box_row_get_index (GTK_LIST_BOX_ROW (dest));
  after = (y > gtk_widget_get_height (dest) / 2.0);

  new_index = dest_index;
  if (dest_index > src_index)
    new_index--;
  if (after)
    new_index++;
  new_index = CLAMP (new_index, 0, n_rows - 1);

  g_object_ref (source);
  gtk_list_box_remove (ed->list, source);
  gtk_list_box_insert (ed->list, source, new_index);
  g_object_unref (source);

  nd_order_changed (ed);
  return TRUE;
}

static gboolean
nd_order_row_key_pressed_cb (GtkEventControllerKey *controller, guint keyval,
                             guint keycode, GdkModifierType state, gpointer user_data)
{
  NdOrderEditor *ed = user_data;
  GtkWidget *row = gtk_event_controller_get_widget (GTK_EVENT_CONTROLLER (controller));
  gint index = gtk_list_box_row_get_index (GTK_LIST_BOX_ROW (row));
  gint new_index;

  if ((state & GDK_CONTROL_MASK) == 0)
    return GDK_EVENT_PROPAGATE;

  switch (keyval)
    {
    case GDK_KEY_Up:
    case GDK_KEY_KP_Up:
      new_index = index - 1;
      break;

    case GDK_KEY_Down:
    case GDK_KEY_KP_Down:
      new_index = index + 1;
      break;

    default:
      return GDK_EVENT_PROPAGATE;
    }

  if (index < 0 || new_index < 0 || new_index >= (gint) ed->order->len)
    return GDK_EVENT_STOP;

  g_object_ref (row);
  gtk_list_box_remove (ed->list, row);
  gtk_list_box_insert (ed->list, row, new_index);
  g_object_unref (row);

  gtk_widget_grab_focus (row);
  nd_order_changed (ed);
  return GDK_EVENT_STOP;
}

/* Move the protocol rows to match @target (a gint array), front to back, and
 * track it in ed->order. Does not notify the caller — for restore/reseed. */
static void
nd_order_lay_out (NdOrderEditor *ed, GArray *target)
{
  for (guint i = 0; i < target->len; i++)
    {
      gint protocol = g_array_index (target, gint, i);
      GtkWidget *match = NULL;

      for (GtkWidget *child = gtk_widget_get_first_child (GTK_WIDGET (ed->list));
           child != NULL && match == NULL;
           child = gtk_widget_get_next_sibling (child))
        {
          gpointer p = g_object_get_data (G_OBJECT (child), ND_ORDER_ROW_PROTOCOL_KEY);

          if (p != NULL && GPOINTER_TO_INT (p) == protocol)
            match = child;
        }

      /* Leave a row that is already in place alone: re-seeding with the order
       * the user just set must not take the keyboard focus off it. */
      if (match == NULL || gtk_list_box_row_get_index (GTK_LIST_BOX_ROW (match)) == (gint) i)
        continue;

      g_object_ref (match);
      gtk_list_box_remove (ed->list, match);
      gtk_list_box_insert (ed->list, match, i);
      g_object_unref (match);
    }

  /* Internal order tracks the rows again; not refilling would leave later
   * drag/keyboard reorders reading a stale length. */
  if (target != ed->order)
    {
      g_array_set_size (ed->order, 0);
      g_array_append_vals (ed->order, target->data, target->len);
    }

  if (ed->restore_row != NULL)
    gtk_widget_set_sensitive (ed->restore_row, !nd_order_is_default (ed));
}

static void
nd_order_restore_cb (AdwButtonRow *row, gpointer user_data)
{
  NdOrderEditor *ed = user_data;

  nd_order_lay_out (ed, ed->default_order);

  /* Only the SIGNAL to the caller is empty — "drop the override, back to the
   * built-in default". */
  if (ed->on_changed != NULL)
    ed->on_changed (NULL, 0, ed->user_data);
}

/* A protocol's enable switch was toggled by the user. */
static void
nd_order_switch_active_cb (GObject *sw, GParamSpec *pspec, gpointer user_data)
{
  NdOrderEditor *ed = user_data;
  gint protocol = GPOINTER_TO_INT (g_object_get_data (sw, ND_ORDER_ROW_PROTOCOL_KEY));

  /* Our own seeding via refresh_switches(): not a user choice. */
  if (ed->updating)
    return;

  if (ed->on_toggled != NULL)
    ed->on_toggled (protocol, gtk_switch_get_active (GTK_SWITCH (sw)), ed->user_data);
}

static GtkWidget *
nd_order_row_new (NdOrderEditor *ed, gint protocol)
{
  GtkWidget *row = adw_action_row_new ();
  GtkWidget *handle = gtk_image_new_from_icon_name ("list-drag-handle-symbolic");
  GtkDragSource *source = gtk_drag_source_new ();
  GtkDropTarget *dtarget = gtk_drop_target_new (G_TYPE_POINTER, GDK_ACTION_MOVE);
  GtkEventController *keys = gtk_event_controller_key_new ();

  g_object_set_data (G_OBJECT (row), ND_ORDER_ROW_PROTOCOL_KEY, GINT_TO_POINTER (protocol));
  adw_preferences_row_set_use_markup (ADW_PREFERENCES_ROW (row), FALSE);
  adw_preferences_row_set_title (ADW_PREFERENCES_ROW (row),
                                 nd_pretty_protocol_name ((NdSinkProtocol) protocol));
  gtk_widget_add_css_class (row, "nd-order-row");
  gtk_list_box_row_set_activatable (GTK_LIST_BOX_ROW (row), FALSE);

  gtk_widget_add_css_class (handle, "dim-label");
  gtk_widget_set_valign (handle, GTK_ALIGN_CENTER);
  gtk_widget_set_tooltip_text (handle, _("Reorder"));
  adw_action_row_add_prefix (ADW_ACTION_ROW (row), handle);

  /* An enable switch, when the caller wired one: this row then does double duty
   * as the protocol's on/off toggle and its priority handle. The initial state
   * is set before connecting, so seeding it does not fire the toggle callback. */
  if (ed->enabled_fn != NULL && ed->on_toggled != NULL)
    {
      GtkWidget *sw = gtk_switch_new ();

      g_object_set_data (G_OBJECT (sw), ND_ORDER_ROW_PROTOCOL_KEY, GINT_TO_POINTER (protocol));
      g_object_set_data (G_OBJECT (row), ND_ORDER_ROW_SWITCH_KEY, sw);
      gtk_widget_set_valign (sw, GTK_ALIGN_CENTER);
      gtk_switch_set_active (GTK_SWITCH (sw), ed->enabled_fn (protocol, ed->user_data));
      gtk_widget_set_tooltip_text (sw, _("Discover Displays"));
      g_signal_connect (sw, "notify::active", G_CALLBACK (nd_order_switch_active_cb), ed);
      adw_action_row_add_suffix (ADW_ACTION_ROW (row), sw);
    }

  gtk_widget_set_focusable (row, TRUE);
  gtk_accessible_update_property (GTK_ACCESSIBLE (row),
                                  GTK_ACCESSIBLE_PROPERTY_DESCRIPTION,
                                  _("Press Ctrl+Up or Ctrl+Down to change this protocol’s priority"),
                                  -1);

  gtk_drag_source_set_actions (source, GDK_ACTION_MOVE);
  g_signal_connect (source, "prepare", G_CALLBACK (nd_order_drag_prepare_cb), ed);
  g_signal_connect (source, "drag-begin", G_CALLBACK (nd_order_drag_begin_cb), ed);
  g_signal_connect (source, "drag-end", G_CALLBACK (nd_order_drag_end_cb), ed);
  g_signal_connect (source, "drag-cancel", G_CALLBACK (nd_order_drag_cancel_cb), ed);
  gtk_widget_add_controller (row, GTK_EVENT_CONTROLLER (source));

  g_signal_connect (dtarget, "motion", G_CALLBACK (nd_order_drop_motion_cb), ed);
  g_signal_connect (dtarget, "leave", G_CALLBACK (nd_order_drop_leave_cb), ed);
  g_signal_connect (dtarget, "drop", G_CALLBACK (nd_order_drop_cb), ed);
  gtk_widget_add_controller (row, GTK_EVENT_CONTROLLER (dtarget));

  g_signal_connect (keys, "key-pressed", G_CALLBACK (nd_order_row_key_pressed_cb), ed);
  gtk_widget_add_controller (row, keys);

  return row;
}

/* @order laid over @protocols, most preferred first; the rest keep their order. */
static void
nd_order_fill (GArray *out, const gint *protocols, gsize n_protocols,
               const gint *order, gsize n_order)
{
  g_autofree gboolean *taken = g_new0 (gboolean, n_protocols);

  for (gsize i = 0; i < n_order; i++)
    for (gsize j = 0; j < n_protocols; j++)
      if (!taken[j] && protocols[j] == order[i])
        {
          gint v = protocols[j];
          g_array_append_val (out, v);
          taken[j] = TRUE;
          break;
        }

  for (gsize j = 0; j < n_protocols; j++)
    if (!taken[j])
      {
        gint v = protocols[j];
        g_array_append_val (out, v);
      }
}

GtkWidget *
nd_protocol_order_editor_new (const gint           *protocols,
                              gsize                 n_protocols,
                              const gint           *order,
                              gsize                 n_order,
                              const gint           *default_order,
                              gsize                 n_default_order,
                              NdProtocolOrderFunc   on_changed,
                              NdProtocolEnabledFunc enabled_fn,
                              NdProtocolToggledFunc on_toggled,
                              gpointer              user_data)
{
  NdOrderEditor *ed;
  GtkWidget *list;

  g_return_val_if_fail (protocols != NULL && n_protocols > 0, NULL);

  nd_order_ensure_css ();

  ed = g_new0 (NdOrderEditor, 1);
  ed->order = g_array_new (FALSE, FALSE, sizeof (gint));
  ed->default_order = g_array_new (FALSE, FALSE, sizeof (gint));
  ed->on_changed = on_changed;
  ed->enabled_fn = enabled_fn;
  ed->on_toggled = on_toggled;
  ed->user_data = user_data;

  /* The built-in order, then the current order laid over the protocol set. */
  nd_order_fill (ed->default_order, protocols, n_protocols, default_order, n_default_order);
  nd_order_fill (ed->order, protocols, n_protocols, order, n_order);

  list = gtk_list_box_new ();
  gtk_list_box_set_selection_mode (GTK_LIST_BOX (list), GTK_SELECTION_NONE);
  gtk_widget_add_css_class (list, "boxed-list");
  ed->list = GTK_LIST_BOX (list);

  for (guint i = 0; i < ed->order->len; i++)
    gtk_list_box_append (ed->list,
                         nd_order_row_new (ed, g_array_index (ed->order, gint, i)));

  {
    GtkWidget *restore = adw_button_row_new ();

    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (restore), _("Restore Default Order"));
    gtk_widget_set_tooltip_text (restore, _("Restore Default Order"));
    g_signal_connect (restore, "activated", G_CALLBACK (nd_order_restore_cb), ed);
    gtk_widget_set_sensitive (restore, !nd_order_is_default (ed));
    gtk_list_box_append (ed->list, restore);
    ed->restore_row = restore;
  }

  g_object_set_data_full (G_OBJECT (list), ND_ORDER_DATA_KEY, ed, nd_order_editor_free);

  return list;
}

void
nd_protocol_order_editor_refresh_switches (GtkWidget *editor)
{
  NdOrderEditor *ed;

  if (editor == NULL)
    return;

  ed = g_object_get_data (G_OBJECT (editor), ND_ORDER_DATA_KEY);
  if (ed == NULL || ed->enabled_fn == NULL)
    return;

  /* Re-seed each row's switch from the source of truth, without treating our own
   * writes as user toggles. Used when that state is learned asynchronously (the
   * client learns it from the daemon after the editor is built). */
  ed->updating = TRUE;
  for (GtkWidget *child = gtk_widget_get_first_child (GTK_WIDGET (ed->list));
       child != NULL;
       child = gtk_widget_get_next_sibling (child))
    {
      GtkWidget *sw = g_object_get_data (G_OBJECT (child), ND_ORDER_ROW_SWITCH_KEY);
      gpointer p = g_object_get_data (G_OBJECT (child), ND_ORDER_ROW_PROTOCOL_KEY);

      if (sw != NULL && p != NULL)
        gtk_switch_set_active (GTK_SWITCH (sw),
                               ed->enabled_fn (GPOINTER_TO_INT (p), ed->user_data));
    }
  ed->updating = FALSE;
}

void
nd_protocol_order_editor_set_order (GtkWidget  *editor,
                                    const gint *order,
                                    gsize       n_order)
{
  NdOrderEditor *ed;

  g_autoptr(GArray) target = NULL;

  if (editor == NULL)
    return;

  ed = g_object_get_data (G_OBJECT (editor), ND_ORDER_DATA_KEY);
  if (ed == NULL)
    return;

  /* Lay @order over the protocol set already in the list (the rows never change,
   * only their order), then move the rows to match. Programmatic — does not
   * notify the caller, so re-seeding from the source of truth is not mistaken
   * for a user edit. */
  target = g_array_new (FALSE, FALSE, sizeof (gint));
  nd_order_fill (target, (const gint *) ed->order->data, ed->order->len, order, n_order);
  nd_order_lay_out (ed, target);
}

/* ------------------------------------------------------------
 * NdPinEntry: four single-digit slots for the AirPlay protocol pairing code
 * ------------------------------------------------------------ */

/* Slot index, stashed on both the GtkEntry and its GtkEditable delegate. */
#define ND_PIN_SLOT_INDEX_KEY "nd-pin-slot-index"

/* Geometry only. The type comes from the "title-2" style class and the dimming
 * from "dim-label", both of which follow the light, dark and high-contrast
 * styles and the user's font size — a hardcoded size or weight would not. */
static const char pin_entry_css[] =
  ".nd-pin-slot {"
  "  min-width: 1.1em;"
  "  padding: 6px 8px;"
  "}";

struct _NdPinEntry
{
  GtkWidget  parent_instance;

  GtkWidget *overlays[ND_PIN_ENTRY_LENGTH];  /* the widget's own children */
  GtkWidget *slots[ND_PIN_ENTRY_LENGTH];     /* GtkEntry, one digit each */
  GtkWidget *dots[ND_PIN_ENTRY_LENGTH];      /* "○", shown while a slot is empty */

  gchar      text[ND_PIN_ENTRY_LENGTH + 1];
  gboolean   complete;

  /* Set while a slot is rewritten from here, so that the digit filter and the
   * change tracking let our own edits through untouched. */
  gboolean updating;

  guint    completed_idle_id;
};

G_DEFINE_TYPE (NdPinEntry, nd_pin_entry, GTK_TYPE_WIDGET)

enum {
  CHANGED,
  COMPLETED,
  N_SIGNALS
};

static guint signals[N_SIGNALS];

static void
nd_pin_entry_ensure_css (void)
{
  static gsize initialized = 0;
  GdkDisplay *display = gdk_display_get_default ();

  /* No display to add the provider to (yet): leave the one-time flag alone, so
   * a later call with a display still installs the styling instead of finding
   * it "already done" for the rest of the process. */
  if (display == NULL)
    return;

  if (g_once_init_enter (&initialized))
    {
      g_autoptr(GtkCssProvider) provider = gtk_css_provider_new ();

      gtk_css_provider_load_from_string (provider, pin_entry_css);
      gtk_style_context_add_provider_for_display (display,
                                                  GTK_STYLE_PROVIDER (provider),
                                                  GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);

      g_once_init_leave (&initialized, 1);
    }
}

/* The placeholder dot belongs to every empty slot except the one being typed
 * into, where the caret speaks for itself. */
static void
nd_pin_entry_update_dots (NdPinEntry *self)
{
  for (guint i = 0; i < ND_PIN_ENTRY_LENGTH; i++)
    {
      const gchar *text = gtk_editable_get_text (GTK_EDITABLE (self->slots[i]));
      gboolean empty = (text == NULL || *text == '\0');
      gboolean focused = (gtk_widget_get_state_flags (self->slots[i]) &
                          GTK_STATE_FLAG_FOCUS_WITHIN) != 0;

      gtk_widget_set_visible (self->dots[i], empty && !focused);
    }
}

static gboolean
nd_pin_entry_emit_completed_cb (gpointer user_data)
{
  NdPinEntry *self = user_data;

  self->completed_idle_id = 0;
  g_signal_emit (self, signals[COMPLETED], 0);

  return G_SOURCE_REMOVE;
}

/* Deferred on purpose: the dialog answers ::completed by closing itself, which
 * must not happen from inside the key-press or ::insert-text emission of the
 * slot that produced the last digit. */
static void
nd_pin_entry_queue_completed (NdPinEntry *self)
{
  if (self->completed_idle_id != 0)
    return;

  self->completed_idle_id = g_idle_add_full (G_PRIORITY_DEFAULT_IDLE,
                                             nd_pin_entry_emit_completed_cb,
                                             g_object_ref (self),
                                             g_object_unref);
}

/* Re-read the slots after any edit: assemble the code, track completion and
 * tell the dialog about it. */
static void
nd_pin_entry_refresh (NdPinEntry *self)
{
  gboolean complete = TRUE;
  gsize n = 0;

  for (guint i = 0; i < ND_PIN_ENTRY_LENGTH; i++)
    {
      const gchar *text = gtk_editable_get_text (GTK_EDITABLE (self->slots[i]));

      if (text != NULL && *text != '\0')
        self->text[n++] = text[0];
      else
        complete = FALSE;
    }
  self->text[n] = '\0';
  self->complete = complete;

  nd_pin_entry_update_dots (self);

  /* Only ::changed here. Typing the fourth digit arms the Pair button; it does
   * not pair, so a mistyped last digit can still be corrected. Confirming is
   * always an explicit act — Enter, or the button. */
  g_signal_emit (self, signals[CHANGED], 0);
}

static void
nd_pin_entry_set_slot (NdPinEntry  *self,
                       guint        index,
                       const gchar *text)
{
  self->updating = TRUE;
  gtk_editable_set_text (GTK_EDITABLE (self->slots[index]), text);
  self->updating = FALSE;
}

/* Empty every slot (without a refresh: the caller is about to rewrite them). */
static void
nd_pin_entry_clear (NdPinEntry *self)
{
  for (guint i = 0; i < ND_PIN_ENTRY_LENGTH; i++)
    nd_pin_entry_set_slot (self, i, "");
}

/* Write @digits into the slots from @index rightwards and park the focus on
 * the next slot to fill. */
static void
nd_pin_entry_fill (NdPinEntry  *self,
                   guint        index,
                   const gchar *digits)
{
  guint i = index;

  for (const gchar *d = digits; *d != '\0' && i < ND_PIN_ENTRY_LENGTH; d++, i++)
    {
      const gchar one[2] = { *d, '\0' };

      nd_pin_entry_set_slot (self, i, one);
    }

  gtk_widget_grab_focus (self->slots[MIN (i, ND_PIN_ENTRY_LENGTH - 1)]);

  nd_pin_entry_refresh (self);
}

/* Digits only. Everything else — letters, emoji, the dashes in a pasted
 * "12-34" — is dropped instead of reaching a slot. */
static void
slot_insert_text_cb (GtkEditable *delegate,
                     const gchar *text,
                     gint         length,
                     gint        *position,
                     gpointer     user_data)
{
  NdPinEntry *self = user_data;
  guint index = GPOINTER_TO_UINT (g_object_get_data (G_OBJECT (delegate),
                                                     ND_PIN_SLOT_INDEX_KEY));
  gchar digits[ND_PIN_ENTRY_LENGTH + 1];
  gsize n = 0;

  /* Our own rewrites are already filtered. */
  if (self->updating)
    return;

  for (gint i = 0; (length < 0 || i < length) && text[i] != '\0'; i++)
    if (g_ascii_isdigit (text[i]) && n < ND_PIN_ENTRY_LENGTH)
      digits[n++] = text[i];
  digits[n] = '\0';

  /* The slots are filled from here, never by the default handler. */
  g_signal_stop_emission_by_name (delegate, "insert-text");

  if (n == 0)
    return;

  /* More than one digit arriving at once is a pasted code, not typing: it is
   * the code from its first digit, so the slots are cleared and it is written
   * from slot 0. Spilling it from the focused slot instead would assemble (and
   * auto-submit) a code that was never on screen — pasting "8149" with the
   * focus on slot 3 would leave "??81". */
  if (n > 1)
    {
      nd_pin_entry_clear (self);
      index = 0;
    }

  nd_pin_entry_fill (self, index, digits);
}

/* Deletions (backspace inside a filled slot) land here. */
static void
slot_changed_cb (GtkEditable *slot,
                 gpointer     user_data)
{
  NdPinEntry *self = user_data;

  if (!self->updating)
    nd_pin_entry_refresh (self);
}

static void
slot_state_flags_changed_cb (GtkWidget    *slot,
                             GtkStateFlags old_flags,
                             gpointer      user_data)
{
  NdPinEntry *self = user_data;

  nd_pin_entry_update_dots (self);
}

static gboolean
slot_key_pressed_cb (GtkEventControllerKey *controller,
                     guint                  keyval,
                     guint                  keycode,
                     GdkModifierType        state,
                     gpointer               user_data)
{
  NdPinEntry *self = user_data;
  GtkWidget *slot = gtk_event_controller_get_widget (GTK_EVENT_CONTROLLER (controller));
  guint index = GPOINTER_TO_UINT (g_object_get_data (G_OBJECT (slot), ND_PIN_SLOT_INDEX_KEY));
  const gchar *text = gtk_editable_get_text (GTK_EDITABLE (slot));
  gboolean empty = (text == NULL || *text == '\0');

  /* Leave Ctrl+V and the like to the entry. */
  if ((state & (GDK_CONTROL_MASK | GDK_ALT_MASK)) != 0)
    return GDK_EVENT_PROPAGATE;

  switch (keyval)
    {
    case GDK_KEY_Return:
    case GDK_KEY_KP_Enter:
    case GDK_KEY_ISO_Enter:
      /* Enter confirms a finished code, and does nothing while it is short. */
      if (self->complete)
        nd_pin_entry_queue_completed (self);
      return GDK_EVENT_STOP;

    case GDK_KEY_BackSpace:
      /* In an empty slot backspace steps back and clears the previous digit;
       * in a filled one it just clears this digit. */
      if (empty && index > 0)
        {
          nd_pin_entry_set_slot (self, index - 1, "");
          gtk_widget_grab_focus (self->slots[index - 1]);
          nd_pin_entry_refresh (self);
          return GDK_EVENT_STOP;
        }
      return GDK_EVENT_PROPAGATE;

    case GDK_KEY_Left:
    case GDK_KEY_KP_Left:
      if (index > 0)
        gtk_widget_grab_focus (self->slots[index - 1]);
      return GDK_EVENT_STOP;

    case GDK_KEY_Right:
    case GDK_KEY_KP_Right:
      if (index + 1 < ND_PIN_ENTRY_LENGTH)
        gtk_widget_grab_focus (self->slots[index + 1]);
      return GDK_EVENT_STOP;

    default:
      return GDK_EVENT_PROPAGATE;
    }
}

static gboolean
nd_pin_entry_grab_focus (GtkWidget *widget)
{
  NdPinEntry *self = ND_PIN_ENTRY (widget);

  return gtk_widget_grab_focus (self->slots[0]);
}

static void
nd_pin_entry_dispose (GObject *object)
{
  NdPinEntry *self = ND_PIN_ENTRY (object);

  g_clear_handle_id (&self->completed_idle_id, g_source_remove);

  for (guint i = 0; i < ND_PIN_ENTRY_LENGTH; i++)
    {
      g_clear_pointer (&self->overlays[i], gtk_widget_unparent);
      self->slots[i] = NULL;
      self->dots[i] = NULL;
    }

  G_OBJECT_CLASS (nd_pin_entry_parent_class)->dispose (object);
}

static void
nd_pin_entry_class_init (NdPinEntryClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);
  GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);

  object_class->dispose = nd_pin_entry_dispose;
  widget_class->grab_focus = nd_pin_entry_grab_focus;

  gtk_widget_class_set_layout_manager_type (widget_class, GTK_TYPE_BOX_LAYOUT);

  /* The four slots are one control, not four loose entries: without a role and
   * a name a screen reader announces an unlabelled container. */
  gtk_widget_class_set_accessible_role (widget_class, GTK_ACCESSIBLE_ROLE_GROUP);

  signals[CHANGED] =
    g_signal_new ("changed",
                  ND_TYPE_PIN_ENTRY,
                  G_SIGNAL_RUN_LAST,
                  0, NULL, NULL, NULL,
                  G_TYPE_NONE, 0);

  signals[COMPLETED] =
    g_signal_new ("completed",
                  ND_TYPE_PIN_ENTRY,
                  G_SIGNAL_RUN_LAST,
                  0, NULL, NULL, NULL,
                  G_TYPE_NONE, 0);
}

static void
nd_pin_entry_init (NdPinEntry *self)
{
  GtkLayoutManager *layout;

  nd_pin_entry_ensure_css ();

  gtk_widget_add_css_class (GTK_WIDGET (self), "nd-pin-entry");
  gtk_widget_set_halign (GTK_WIDGET (self), GTK_ALIGN_CENTER);

  layout = gtk_widget_get_layout_manager (GTK_WIDGET (self));
  gtk_box_layout_set_spacing (GTK_BOX_LAYOUT (layout), 8);
  gtk_box_layout_set_homogeneous (GTK_BOX_LAYOUT (layout), TRUE);

  for (guint i = 0; i < ND_PIN_ENTRY_LENGTH; i++)
    {
      GtkWidget *overlay, *slot, *dot;
      GtkEventController *keys;
      GtkEditable *delegate;

      g_autofree gchar *a11y_label = NULL;

      slot = gtk_entry_new ();
      gtk_entry_set_max_length (GTK_ENTRY (slot), 1);
      gtk_editable_set_width_chars (GTK_EDITABLE (slot), 1);
      gtk_editable_set_max_width_chars (GTK_EDITABLE (slot), 1);
      gtk_editable_set_alignment (GTK_EDITABLE (slot), 0.5);
      gtk_entry_set_input_purpose (GTK_ENTRY (slot), GTK_INPUT_PURPOSE_DIGITS);
      gtk_entry_set_input_hints (GTK_ENTRY (slot),
                                 GTK_INPUT_HINT_NO_EMOJI | GTK_INPUT_HINT_NO_SPELLCHECK);
      gtk_widget_add_css_class (slot, "nd-pin-slot");
      gtk_widget_add_css_class (slot, "title-2");
      g_object_set_data (G_OBJECT (slot), ND_PIN_SLOT_INDEX_KEY, GUINT_TO_POINTER (i));
      /* One label per slot: a screen reader announcing "Pairing code digit"
       * four times over says nothing about where the focus is. */
      a11y_label = g_strdup_printf (_("Pairing code digit %u of %u"),
                                    i + 1, (guint) ND_PIN_ENTRY_LENGTH);
      gtk_accessible_update_property (GTK_ACCESSIBLE (slot),
                                      GTK_ACCESSIBLE_PROPERTY_LABEL,
                                      a11y_label,
                                      -1);

      /* GtkEntry emits ::insert-text on its delegate, so the digit filter has
       * to be connected there. */
      delegate = gtk_editable_get_delegate (GTK_EDITABLE (slot));
      g_object_set_data (G_OBJECT (delegate), ND_PIN_SLOT_INDEX_KEY, GUINT_TO_POINTER (i));
      g_signal_connect (delegate, "insert-text", G_CALLBACK (slot_insert_text_cb), self);

      g_signal_connect (slot, "changed", G_CALLBACK (slot_changed_cb), self);
      g_signal_connect (slot, "state-flags-changed",
                        G_CALLBACK (slot_state_flags_changed_cb), self);

      /* Capture phase: Enter, backspace and the arrows have to be seen before
       * the entry's own key bindings swallow them. */
      keys = gtk_event_controller_key_new ();
      gtk_event_controller_set_propagation_phase (keys, GTK_PHASE_CAPTURE);
      g_signal_connect (keys, "key-pressed", G_CALLBACK (slot_key_pressed_cb), self);
      gtk_widget_add_controller (slot, keys);

      dot = gtk_label_new ("○");
      gtk_widget_add_css_class (dot, "title-2");
      gtk_widget_add_css_class (dot, "dim-label");
      gtk_widget_set_can_target (dot, FALSE);
      gtk_widget_set_can_focus (dot, FALSE);
      /* Decoration: the slot behind it already carries the digit label. */
      gtk_accessible_update_state (GTK_ACCESSIBLE (dot),
                                   GTK_ACCESSIBLE_STATE_HIDDEN, TRUE, -1);
      gtk_widget_set_halign (dot, GTK_ALIGN_CENTER);
      gtk_widget_set_valign (dot, GTK_ALIGN_CENTER);

      overlay = gtk_overlay_new ();
      gtk_overlay_set_child (GTK_OVERLAY (overlay), slot);
      gtk_overlay_add_overlay (GTK_OVERLAY (overlay), dot);
      gtk_widget_set_parent (overlay, GTK_WIDGET (self));

      self->overlays[i] = overlay;
      self->slots[i] = slot;
      self->dots[i] = dot;
    }

  self->text[0] = '\0';
  nd_pin_entry_update_dots (self);
}

GtkWidget *
nd_pin_entry_new (void)
{
  return g_object_new (ND_TYPE_PIN_ENTRY, NULL);
}

const gchar *
nd_pin_entry_get_text (NdPinEntry *self)
{
  g_return_val_if_fail (ND_IS_PIN_ENTRY (self), "");

  return self->text;
}

gboolean
nd_pin_entry_is_complete (NdPinEntry *self)
{
  g_return_val_if_fail (ND_IS_PIN_ENTRY (self), FALSE);

  return self->complete;
}

void
nd_pin_entry_focus_first (NdPinEntry *self)
{
  g_return_if_fail (ND_IS_PIN_ENTRY (self));

  gtk_widget_grab_focus (self->slots[0]);
}

/* ------------------------------------------------------------
 * The shared AirPlay protocol pairing-code dialog
 * ------------------------------------------------------------ */

#define ND_PIN_RESPONSE_PAIR "pair"
#define ND_PIN_RESPONSE_CANCEL "cancel"
#define ND_PIN_DIALOG_DATA_KEY "nd-pin-dialog"

typedef struct
{
  NdPinDialogFunc callback;
  gpointer        user_data;
  GDestroyNotify  user_data_destroy;

  /* Held, not borrowed: this data is only released when the dialog is
   * finalized, which is after the dialog has dropped its widgets. A disposed
   * NdPinEntry still answers get_text()/is_complete(). */
  GtkWidget *pin_entry;
  gboolean   answered;
} NdPinDialogData;

/* Hand the outcome to the owner, once per dialog. */
static void
nd_pin_dialog_answer (AdwAlertDialog *dialog,
                      gboolean        confirmed)
{
  NdPinDialogData *data = g_object_get_data (G_OBJECT (dialog), ND_PIN_DIALOG_DATA_KEY);
  NdPinEntry *pin_entry;
  const gchar *pin = NULL;

  if (data == NULL || data->answered)
    return;

  data->answered = TRUE;

  pin_entry = ND_PIN_ENTRY (data->pin_entry);
  if (confirmed && nd_pin_entry_is_complete (pin_entry))
    pin = nd_pin_entry_get_text (pin_entry);

  if (data->callback != NULL)
    data->callback (pin, data->user_data);
}

static void
nd_pin_dialog_data_free (gpointer user_data)
{
  NdPinDialogData *data = user_data;

  /* The dialog went away without a response of its own (the window it was
   * presented on was destroyed, say): the owner still gets its one callback,
   * so that it can drop whatever it was holding for this prompt. */
  if (!data->answered)
    {
      data->answered = TRUE;
      if (data->callback != NULL)
        data->callback (NULL, data->user_data);
    }

  if (data->user_data_destroy != NULL)
    data->user_data_destroy (data->user_data);

  g_clear_object (&data->pin_entry);
  g_free (data);
}

static void
nd_pin_dialog_response_cb (AdwAlertDialog *dialog,
                           const gchar    *response,
                           gpointer        user_data)
{
  nd_pin_dialog_answer (dialog, g_strcmp0 (response, ND_PIN_RESPONSE_PAIR) == 0);
}

/* Enter on a finished code: the user confirmed, so pair. */
static void
nd_pin_dialog_completed_cb (NdPinEntry     *pin_entry,
                            AdwAlertDialog *dialog)
{
  nd_pin_dialog_answer (dialog, TRUE);
  adw_dialog_close (ADW_DIALOG (dialog));
}

static void
nd_pin_dialog_changed_cb (NdPinEntry     *pin_entry,
                          AdwAlertDialog *dialog)
{
  adw_alert_dialog_set_response_enabled (dialog, ND_PIN_RESPONSE_PAIR,
                                         nd_pin_entry_is_complete (pin_entry));
}

AdwDialog *
nd_pin_dialog_present (GtkWidget      *parent,
                       const gchar    *display_name,
                       NdPinDialogFunc callback,
                       gpointer        user_data,
                       GDestroyNotify  user_data_destroy)
{
  AdwDialog *dialog;
  GtkWidget *pin_entry;
  NdPinDialogData *data;
  g_autofree gchar *body = NULL;

  /* No dialog to present, but @user_data is ours from here on: honor the
   * "callback runs exactly once, then the data is released" contract, so the
   * caller drops whatever it was holding for this prompt. */
  if (!GTK_IS_WIDGET (parent))
    {
      g_critical ("%s: assertion 'GTK_IS_WIDGET (parent)' failed", G_STRFUNC);

      if (callback != NULL)
        callback (NULL, user_data);
      if (user_data_destroy != NULL)
        user_data_destroy (user_data);
      return NULL;
    }

  if (display_name != NULL && *display_name != '\0')
    body = g_strdup_printf (_("Enter the code shown on %s"),
                            display_name);
  else
    body = g_strdup (_("Enter the code shown on the display"));

  dialog = adw_alert_dialog_new (_("Pairing Code"), body);

  pin_entry = nd_pin_entry_new ();
  adw_alert_dialog_set_extra_child (ADW_ALERT_DIALOG (dialog), pin_entry);

  adw_alert_dialog_add_responses (ADW_ALERT_DIALOG (dialog),
                                  ND_PIN_RESPONSE_CANCEL, _("Cancel"),
                                  ND_PIN_RESPONSE_PAIR, _("Pair"),
                                  NULL);
  adw_alert_dialog_set_response_appearance (ADW_ALERT_DIALOG (dialog),
                                            ND_PIN_RESPONSE_PAIR,
                                            ADW_RESPONSE_SUGGESTED);
  /* There is nothing to send until all four digits are in. */
  adw_alert_dialog_set_response_enabled (ADW_ALERT_DIALOG (dialog),
                                         ND_PIN_RESPONSE_PAIR, FALSE);
  adw_alert_dialog_set_default_response (ADW_ALERT_DIALOG (dialog), ND_PIN_RESPONSE_PAIR);
  adw_alert_dialog_set_close_response (ADW_ALERT_DIALOG (dialog), ND_PIN_RESPONSE_CANCEL);

  data = g_new0 (NdPinDialogData, 1);
  data->callback = callback;
  data->user_data = user_data;
  data->user_data_destroy = user_data_destroy;
  /* The dialog sank the floating ref in set_extra_child() above. */
  data->pin_entry = g_object_ref (pin_entry);
  g_object_set_data_full (G_OBJECT (dialog), ND_PIN_DIALOG_DATA_KEY,
                          data, nd_pin_dialog_data_free);

  g_signal_connect (dialog, "response", G_CALLBACK (nd_pin_dialog_response_cb), NULL);
  g_signal_connect_object (pin_entry, "completed",
                           G_CALLBACK (nd_pin_dialog_completed_cb), dialog, 0);
  g_signal_connect_object (pin_entry, "changed",
                           G_CALLBACK (nd_pin_dialog_changed_cb), dialog, 0);

  adw_dialog_set_focus (dialog, pin_entry);
  adw_dialog_present (dialog, parent);
  /* Authoritative: the dialog focuses its default response on present. */
  nd_pin_entry_focus_first (ND_PIN_ENTRY (pin_entry));

  return dialog;
}
