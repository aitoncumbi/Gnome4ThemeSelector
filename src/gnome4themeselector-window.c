/* gnome4themeselector-window.c
 *
 * Copyright 2026 Aiton
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "config.h"
#include <glib/gi18n.h>
#include <glib/gstdio.h>

#include "gnome4themeselector-window.h"

/* ThemeGroup must be declared before the window struct uses it */
typedef struct {
  char      *base_name;
  GPtrArray *full_names;
  GPtrArray *variant_labels;
} ThemeGroup;

static void theme_group_free (ThemeGroup *g);

struct _Gnome4themeselectorWindow
{
  AdwApplicationWindow  parent_instance;

  /* Template widgets */
  GtkFlowBox       *theme_grid;
  GtkButton        *apply_button;
  GtkLabel         *themes_count_label;
  GtkLabel         *detail_label;
  GtkBox           *preview_box;
  AdwPreferencesGroup *variant_group;
  AdwComboRow      *variant_row;
  AdwComboRow      *accent_row;
  AdwSwitchRow     *dark_switch_row;
  AdwSwitchRow     *hc_switch_row;

  /* Settings */
  GSettings        *desktop_settings;
  GSettings        *app_settings;
  GSettings        *a11y_settings;

  /* State */
  char             *previewed_theme;
  char             *applied_theme;
  GPtrArray        *theme_groups;   /* GPtrArray<ThemeGroup*>, owns groups */
  ThemeGroup       *previewed_group; /* non-owning pointer into theme_groups */
  guint             previewed_var_idx;
  gboolean          updating_ui;    /* suppress signal re-entrance */

  /* Live preview CSS provider (applied to display, swapped on selection change) */
  GtkCssProvider   *preview_provider;

  /* File monitoring */
  GPtrArray        *dir_monitors;   /* GPtrArray<GFileMonitor*> */
  guint             refresh_source; /* debounce timeout id */
};

G_DEFINE_FINAL_TYPE (Gnome4themeselectorWindow, gnome4themeselector_window, ADW_TYPE_APPLICATION_WINDOW)

/* --------------------------------------------------------------------------
 * Accent color table (matches GNOME 47+ org.gnome.desktop.interface accent-color)
 * -------------------------------------------------------------------------- */

static const struct { const char *label; const char *id; } ACCENTS[] = {
  { N_("Blue"),   "blue"   },
  { N_("Teal"),   "teal"   },
  { N_("Green"),  "green"  },
  { N_("Yellow"), "yellow" },
  { N_("Orange"), "orange" },
  { N_("Red"),    "red"    },
  { N_("Pink"),   "pink"   },
  { N_("Purple"), "purple" },
  { N_("Slate"),  "slate"  },
};

/* --------------------------------------------------------------------------
 * ThemeGroup
 * -------------------------------------------------------------------------- */

static void
theme_group_free (ThemeGroup *g)
{
  g_free (g->base_name);
  g_ptr_array_unref (g->full_names);
  g_ptr_array_unref (g->variant_labels);
  g_free (g);
}

/* --------------------------------------------------------------------------
 * Theme discovery
 * -------------------------------------------------------------------------- */

static GPtrArray *
discover_themes (void)
{
  GPtrArray *themes = g_ptr_array_new_with_free_func (g_free);
  GHashTable *seen = g_hash_table_new (g_str_hash, g_str_equal);

  const char *home = g_get_home_dir ();
  char *dirs[] = {
    g_build_filename (home, ".local", "share", "themes", NULL),
    g_build_filename (home, ".themes", NULL),
    g_strdup ("/usr/share/themes"),
    NULL,
  };

  for (int i = 0; dirs[i] != NULL; i++)
    {
      GDir *dir = g_dir_open (dirs[i], 0, NULL);
      if (dir != NULL)
        {
          const char *entry;
          while ((entry = g_dir_read_name (dir)) != NULL)
            {
              if (g_hash_table_contains (seen, entry))
                continue;

              g_autofree char *css = g_build_filename (dirs[i], entry, "gtk-4.0", "gtk.css", NULL);
              if (g_file_test (css, G_FILE_TEST_EXISTS))
                {
                  char *name = g_strdup (entry);
                  g_ptr_array_add (themes, name);
                  g_hash_table_add (seen, name);
                }
            }
          g_dir_close (dir);
        }
      g_free (dirs[i]);
    }

  g_hash_table_destroy (seen);
  g_ptr_array_sort (themes, (GCompareFunc) g_ascii_strcasecmp);
  return themes;
}

/* Group a flat list of theme names by the segment before the first '-'. */
static GPtrArray *
group_themes (GPtrArray *flat)
{
  GHashTable *map    = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  GPtrArray  *groups = g_ptr_array_new_with_free_func ((GDestroyNotify) theme_group_free);

  for (guint i = 0; i < flat->len; i++)
    {
      const char *name = g_ptr_array_index (flat, i);
      const char *dash = strchr (name, '-');

      char *base;
      char *variant;

      if (dash != NULL)
        {
          base    = g_strndup (name, dash - name);
          variant = g_strdup (dash + 1);
        }
      else
        {
          base    = g_strdup (name);
          variant = NULL;
        }

      ThemeGroup *grp = g_hash_table_lookup (map, base);
      if (grp == NULL)
        {
          grp                 = g_new0 (ThemeGroup, 1);
          grp->base_name      = g_strdup (base);
          grp->full_names     = g_ptr_array_new_with_free_func (g_free);
          grp->variant_labels = g_ptr_array_new_with_free_func (g_free);
          g_ptr_array_add (groups, grp);
          g_hash_table_insert (map, g_strdup (base), grp);
        }

      g_ptr_array_add (grp->full_names, g_strdup (name));
      g_ptr_array_add (grp->variant_labels,
                       variant != NULL ? variant : g_strdup (_("Default")));
      g_free (base);
    }

  g_hash_table_destroy (map);
  return groups;
}

/* --------------------------------------------------------------------------
 * Theme file helpers
 * -------------------------------------------------------------------------- */

static char *
find_theme_thumbnail_from_css (const char *css_path)
{
  g_autofree char *gtk4_dir   = g_path_get_dirname (css_path);
  g_autofree char *theme_root = g_path_get_dirname (gtk4_dir);
  const char *names[]       = { "thumbnail.png", "preview.png", "screenshot.png", NULL };
  const char *search_dirs[] = { gtk4_dir, theme_root, NULL };

  for (int d = 0; search_dirs[d] != NULL; d++)
    for (int i = 0; names[i] != NULL; i++)
      {
        g_autofree char *path = g_build_filename (search_dirs[d], names[i], NULL);
        if (g_file_test (path, G_FILE_TEST_EXISTS))
          return g_steal_pointer (&path);
      }
  return NULL;
}

static char *
find_theme_gtk4_css (const char *theme_name)
{
  const char *home = g_get_home_dir ();
  g_autofree char *user_local  = g_build_filename (home, ".local", "share", "themes", NULL);
  g_autofree char *user_themes = g_build_filename (home, ".themes", NULL);
  const char *dirs[] = { user_local, user_themes, "/usr/share/themes", NULL };

  for (int i = 0; dirs[i] != NULL; i++)
    {
      g_autofree char *css = g_build_filename (dirs[i], theme_name, "gtk-4.0", "gtk.css", NULL);
      if (g_file_test (css, G_FILE_TEST_EXISTS))
        return g_steal_pointer (&css);
    }
  return NULL;
}

/* --------------------------------------------------------------------------
 * Image widget helper
 * -------------------------------------------------------------------------- */

static GtkWidget *
make_image_widget (const char *theme_name)
{
  g_autofree char *css_path   = find_theme_gtk4_css (theme_name);
  g_autofree char *thumb_path = css_path ? find_theme_thumbnail_from_css (css_path) : NULL;

  if (thumb_path != NULL)
    {
      GtkWidget *picture = gtk_picture_new_for_filename (thumb_path);
      gtk_picture_set_content_fit (GTK_PICTURE (picture), GTK_CONTENT_FIT_COVER);
      gtk_picture_set_can_shrink (GTK_PICTURE (picture), TRUE);
      return picture;
    }

  GtkWidget *box  = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  GtkWidget *icon = gtk_image_new_from_icon_name ("image-x-generic-symbolic");
  gtk_image_set_pixel_size (GTK_IMAGE (icon), 32);
  gtk_widget_set_vexpand (icon, TRUE);
  gtk_widget_set_valign (icon, GTK_ALIGN_CENTER);
  gtk_widget_add_css_class (icon, "dim-label");
  gtk_box_append (GTK_BOX (box), icon);
  return box;
}

/* --------------------------------------------------------------------------
 * Flatpak helpers
 * -------------------------------------------------------------------------- */

static void
remove_dir_recursive (GFile *dir)
{
  g_autoptr(GFileEnumerator) iter =
    g_file_enumerate_children (dir,
                               G_FILE_ATTRIBUTE_STANDARD_NAME ","
                               G_FILE_ATTRIBUTE_STANDARD_TYPE,
                               G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS,
                               NULL, NULL);
  if (iter == NULL)
    return;

  GFileInfo *info;
  while ((info = g_file_enumerator_next_file (iter, NULL, NULL)) != NULL)
    {
      const char *name = g_file_info_get_name (info);
      g_autoptr(GFile) child = g_file_get_child (dir, name);
      if (g_file_info_get_file_type (info) == G_FILE_TYPE_DIRECTORY)
        remove_dir_recursive (child);
      else
        g_file_delete (child, NULL, NULL);
      g_object_unref (info);
    }

  g_file_delete (dir, NULL, NULL);
}

static void
copy_dir_recursive (GFile *src, GFile *dst)
{
  g_file_make_directory_with_parents (dst, NULL, NULL);

  g_autoptr(GFileEnumerator) iter =
    g_file_enumerate_children (src,
                               G_FILE_ATTRIBUTE_STANDARD_NAME ","
                               G_FILE_ATTRIBUTE_STANDARD_TYPE,
                               G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS,
                               NULL, NULL);
  if (iter == NULL)
    return;

  GFileInfo *info;
  while ((info = g_file_enumerator_next_file (iter, NULL, NULL)) != NULL)
    {
      const char *name = g_file_info_get_name (info);
      g_autoptr(GFile) src_child = g_file_get_child (src, name);
      g_autoptr(GFile) dst_child = g_file_get_child (dst, name);
      if (g_file_info_get_file_type (info) == G_FILE_TYPE_DIRECTORY)
        copy_dir_recursive (src_child, dst_child);
      else
        g_file_copy (src_child, dst_child, G_FILE_COPY_OVERWRITE, NULL, NULL, NULL, NULL);
      g_object_unref (info);
    }
}

static GPtrArray *
enumerate_flatpak_apps (void)
{
  GPtrArray  *app_ids = g_ptr_array_new_with_free_func (g_free);
  GHashTable *seen    = g_hash_table_new (g_str_hash, g_str_equal);
  const char *home    = g_get_home_dir ();

  g_autofree char *user_dir = g_build_filename (home, ".local", "share", "flatpak", "app", NULL);
  const char *dirs[] = { user_dir, "/var/lib/flatpak/app", NULL };

  for (int i = 0; dirs[i] != NULL; i++)
    {
      GDir *dir = g_dir_open (dirs[i], 0, NULL);
      if (dir == NULL)
        continue;
      const char *entry;
      while ((entry = g_dir_read_name (dir)) != NULL)
        {
          if (g_strcmp0 (entry, "org.aitonc.gnome4themeselector") == 0)
            continue;
          if (!g_hash_table_contains (seen, entry))
            {
              char *id = g_strdup (entry);
              g_ptr_array_add (app_ids, id);
              g_hash_table_add (seen, id);
            }
        }
      g_dir_close (dir);
    }

  g_hash_table_destroy (seen);
  return app_ids;
}

static void
apply_theme_to_flatpak_apps (const char *theme_name)
{
  g_autofree char *css_path = find_theme_gtk4_css (theme_name);
  if (css_path == NULL)
    return;

  g_autofree char     *src_dir_path = g_path_get_dirname (css_path);
  g_autoptr(GFile)     src_dir      = g_file_new_for_path (src_dir_path);
  const char          *home         = g_get_home_dir ();
  g_autoptr(GPtrArray) app_ids      = enumerate_flatpak_apps ();

  for (guint i = 0; i < app_ids->len; i++)
    {
      const char *app_id = g_ptr_array_index (app_ids, i);

      g_autofree char *gtk4_dir  = g_build_filename (home, ".var", "app", app_id,
                                                      "config", "gtk-4.0", NULL);
      g_autofree char *gtk4_css  = g_build_filename (gtk4_dir, "gtk.css", NULL);
      g_autofree char *theme_dst = g_build_filename (gtk4_dir, "gnome4themeselector-theme", NULL);
      g_autoptr(GFile) dst_dir   = g_file_new_for_path (theme_dst);

      remove_dir_recursive (dst_dir);
      copy_dir_recursive (src_dir, dst_dir);

      g_mkdir_with_parents (gtk4_dir, 0755);
      g_file_set_contents (gtk4_css,
                           "@import url(\"gnome4themeselector-theme/gtk.css\");\n",
                           -1, NULL);
    }
}

static void
apply_flatpak_thread (GTask        *task,
                      gpointer      source_object,
                      gpointer      task_data,
                      GCancellable *cancellable)
{
  apply_theme_to_flatpak_apps ((const char *) task_data);
  g_task_return_boolean (task, TRUE);
}

static void
apply_gtk4_theme (const char *theme_name)
{
  const char *home = g_get_home_dir ();
  g_autofree char *gtk4_dir    = g_build_filename (home, ".config", "gtk-4.0", NULL);
  g_autofree char *gtk4_css    = g_build_filename (gtk4_dir, "gtk.css", NULL);
  g_autofree char *cached_path = g_build_filename (gtk4_dir, "gnome4themeselector-theme", NULL);
  g_autofree char *css_path    = find_theme_gtk4_css (theme_name);
  g_autoptr(GFile) cached_dir  = g_file_new_for_path (cached_path);

  remove_dir_recursive (cached_dir);

  if (css_path == NULL)
    {
      g_remove (gtk4_css);
      return;
    }

  {
    g_autofree char *src_dir_path = g_path_get_dirname (css_path);
    g_autoptr(GFile) src_dir = g_file_new_for_path (src_dir_path);
    copy_dir_recursive (src_dir, cached_dir);
  }

  g_mkdir_with_parents (gtk4_dir, 0755);
  g_file_set_contents (gtk4_css,
                       "@import url(\"gnome4themeselector-theme/gtk.css\");\n",
                       -1, NULL);
}

/* --------------------------------------------------------------------------
 * Live CSS preview — swaps a GtkCssProvider on the whole display
 * -------------------------------------------------------------------------- */

static void
preview_theme_css (Gnome4themeselectorWindow *self, const char *theme_name)
{
  GdkDisplay *display = gdk_display_get_default ();

  if (self->preview_provider != NULL)
    {
      gtk_style_context_remove_provider_for_display (display,
        GTK_STYLE_PROVIDER (self->preview_provider));
      g_clear_object (&self->preview_provider);
    }

  if (theme_name == NULL)
    return;

  g_autofree char *css_path = find_theme_gtk4_css (theme_name);
  if (css_path == NULL)
    return;

  self->preview_provider = gtk_css_provider_new ();
  g_autoptr(GFile) css_file = g_file_new_for_path (css_path);
  gtk_css_provider_load_from_file (self->preview_provider, css_file);
  gtk_style_context_add_provider_for_display (display,
    GTK_STYLE_PROVIDER (self->preview_provider),
    GTK_STYLE_PROVIDER_PRIORITY_USER + 1);
}

/* --------------------------------------------------------------------------
 * GTK widget preview
 * -------------------------------------------------------------------------- */

static GtkWidget *
build_gtk_preview (void)
{
  GtkWidget *root = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  gtk_widget_set_can_target (root, FALSE);

  /* Mini header bar */
  GtkWidget *header = gtk_center_box_new ();
  gtk_widget_add_css_class (header, "toolbar");
  gtk_widget_set_size_request (header, -1, 38);

  GtkWidget *hamburger = gtk_image_new_from_icon_name ("open-menu-symbolic");
  gtk_widget_set_margin_start (hamburger, 10);
  gtk_center_box_set_start_widget (GTK_CENTER_BOX (header), hamburger);

  GtkWidget *win_title = gtk_label_new ("Settings");
  gtk_widget_add_css_class (win_title, "heading");
  gtk_center_box_set_center_widget (GTK_CENTER_BOX (header), win_title);

  GtkWidget *close_icon = gtk_image_new_from_icon_name ("window-close-symbolic");
  gtk_widget_set_margin_end (close_icon, 10);
  gtk_center_box_set_end_widget (GTK_CENTER_BOX (header), close_icon);

  gtk_box_append (GTK_BOX (root), header);
  gtk_box_append (GTK_BOX (root), gtk_separator_new (GTK_ORIENTATION_HORIZONTAL));

  /* Body: sidebar + vertical separator + content */
  GtkWidget *body = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_widget_set_vexpand (body, TRUE);
  gtk_box_append (GTK_BOX (root), body);

  /* Navigation sidebar */
  GtkWidget *sidebar = gtk_list_box_new ();
  gtk_widget_add_css_class (sidebar, "navigation-sidebar");
  gtk_widget_set_size_request (sidebar, 110, -1);
  gtk_list_box_set_selection_mode (GTK_LIST_BOX (sidebar), GTK_SELECTION_SINGLE);

  GtkWidget *sh_label = gtk_label_new ("Settings");
  gtk_widget_add_css_class (sh_label, "caption-heading");
  gtk_widget_add_css_class (sh_label, "dim-label");
  gtk_widget_set_margin_top (sh_label, 6);
  gtk_widget_set_margin_bottom (sh_label, 6);
  gtk_widget_set_margin_start (sh_label, 12);
  gtk_widget_set_halign (sh_label, GTK_ALIGN_START);
  GtkListBoxRow *sh_row = GTK_LIST_BOX_ROW (gtk_list_box_row_new ());
  gtk_list_box_row_set_activatable (sh_row, FALSE);
  gtk_list_box_row_set_selectable (sh_row, FALSE);
  gtk_list_box_row_set_child (sh_row, sh_label);
  gtk_list_box_append (GTK_LIST_BOX (sidebar), GTK_WIDGET (sh_row));

  static const struct { const char *icon; const char *label; } NAV[] = {
    { "preferences-system-symbolic",  "General"    },
    { "applications-graphics-symbolic", "Appearance" },
    { "audio-volume-high-symbolic",   "Sound"      },
    { "system-lock-screen-symbolic",  "Privacy"    },
  };
  GtkListBoxRow *appearance_row = NULL;
  for (guint i = 0; i < G_N_ELEMENTS (NAV); i++)
    {
      GtkWidget *row_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
      gtk_widget_set_margin_top (row_box, 6);
      gtk_widget_set_margin_bottom (row_box, 6);
      gtk_widget_set_margin_start (row_box, 12);
      gtk_widget_set_margin_end (row_box, 12);
      GtkWidget *nav_icon = gtk_image_new_from_icon_name (NAV[i].icon);
      gtk_image_set_pixel_size (GTK_IMAGE (nav_icon), 16);
      gtk_box_append (GTK_BOX (row_box), nav_icon);
      gtk_box_append (GTK_BOX (row_box), gtk_label_new (NAV[i].label));
      GtkListBoxRow *nav_row = GTK_LIST_BOX_ROW (gtk_list_box_row_new ());
      gtk_list_box_row_set_child (nav_row, row_box);
      gtk_list_box_append (GTK_LIST_BOX (sidebar), GTK_WIDGET (nav_row));
      if (i == 1)
        appearance_row = nav_row;
    }
  if (appearance_row)
    gtk_list_box_select_row (GTK_LIST_BOX (sidebar), appearance_row);

  gtk_box_append (GTK_BOX (body), sidebar);
  gtk_box_append (GTK_BOX (body), gtk_separator_new (GTK_ORIENTATION_VERTICAL));

  /* Content pane */
  GtkWidget *content = gtk_box_new (GTK_ORIENTATION_VERTICAL, 12);
  gtk_widget_set_margin_top (content, 14);
  gtk_widget_set_margin_start (content, 14);
  gtk_widget_set_margin_end (content, 14);
  gtk_widget_set_hexpand (content, TRUE);
  gtk_widget_set_vexpand (content, TRUE);

  GtkWidget *content_title = gtk_label_new ("Appearance");
  gtk_widget_add_css_class (content_title, "title-4");
  gtk_widget_set_halign (content_title, GTK_ALIGN_START);
  gtk_box_append (GTK_BOX (content), content_title);

  GtkWidget *pref_list = gtk_list_box_new ();
  gtk_widget_add_css_class (pref_list, "boxed-list");
  gtk_list_box_set_selection_mode (GTK_LIST_BOX (pref_list), GTK_SELECTION_NONE);

  static const struct { const char *label; gboolean on; } PREF_ROWS[] = {
    { "Dark style",  TRUE  },
    { "Animations",  TRUE  },
    { "Large text",  FALSE },
  };
  for (guint i = 0; i < G_N_ELEMENTS (PREF_ROWS); i++)
    {
      GtkWidget *row_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
      gtk_widget_set_margin_top (row_box, 10);
      gtk_widget_set_margin_bottom (row_box, 10);
      gtk_widget_set_margin_start (row_box, 14);
      gtk_widget_set_margin_end (row_box, 14);
      GtkWidget *row_lbl = gtk_label_new (PREF_ROWS[i].label);
      gtk_widget_set_hexpand (row_lbl, TRUE);
      gtk_widget_set_halign (row_lbl, GTK_ALIGN_START);
      gtk_box_append (GTK_BOX (row_box), row_lbl);
      GtkWidget *sw = gtk_switch_new ();
      gtk_switch_set_active (GTK_SWITCH (sw), PREF_ROWS[i].on);
      gtk_widget_set_can_target (sw, FALSE);
      gtk_widget_set_valign (sw, GTK_ALIGN_CENTER);
      gtk_box_append (GTK_BOX (row_box), sw);
      GtkListBoxRow *pref_row = GTK_LIST_BOX_ROW (gtk_list_box_row_new ());
      gtk_list_box_row_set_child (pref_row, row_box);
      gtk_list_box_append (GTK_LIST_BOX (pref_list), GTK_WIDGET (pref_row));
    }
  gtk_box_append (GTK_BOX (content), pref_list);

  GtkWidget *btn_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_widget_set_halign (btn_box, GTK_ALIGN_END);
  gtk_widget_set_margin_top (btn_box, 4);
  GtkWidget *cancel_btn = gtk_button_new_with_label ("Cancel");
  gtk_widget_set_can_target (cancel_btn, FALSE);
  gtk_box_append (GTK_BOX (btn_box), cancel_btn);
  GtkWidget *apply_btn = gtk_button_new_with_label ("Apply");
  gtk_widget_add_css_class (apply_btn, "suggested-action");
  gtk_widget_set_can_target (apply_btn, FALSE);
  gtk_box_append (GTK_BOX (btn_box), apply_btn);
  gtk_box_append (GTK_BOX (content), btn_box);

  gtk_box_append (GTK_BOX (body), content);
  return root;
}

/* --------------------------------------------------------------------------
 * Detail panel
 * -------------------------------------------------------------------------- */

static void
update_detail_panel (Gnome4themeselectorWindow *self)
{
  ThemeGroup *group = self->previewed_group;

  /* Clear the preview box */
  GtkWidget *child;
  while ((child = gtk_widget_get_first_child (GTK_WIDGET (self->preview_box))) != NULL)
    gtk_box_remove (self->preview_box, child);

  if (group == NULL)
    {
      gtk_label_set_text (self->detail_label, _("Select a theme"));
      gtk_widget_set_visible (GTK_WIDGET (self->variant_group), FALSE);
      return;
    }

  gtk_label_set_text (self->detail_label, group->base_name);

  /* Variant dropdown */
  if (group->full_names->len > 1)
    {
      self->updating_ui = TRUE;
      GtkStringList *sl = gtk_string_list_new (NULL);
      for (guint i = 0; i < group->variant_labels->len; i++)
        gtk_string_list_append (sl, g_ptr_array_index (group->variant_labels, i));
      adw_combo_row_set_model (self->variant_row, G_LIST_MODEL (sl));
      adw_combo_row_set_selected (self->variant_row, self->previewed_var_idx);
      self->updating_ui = FALSE;
      gtk_widget_set_visible (GTK_WIDGET (self->variant_group), TRUE);
    }
  else
    {
      gtk_widget_set_visible (GTK_WIDGET (self->variant_group), FALSE);
    }

  /* GTK widget preview */
  GtkWidget *preview = build_gtk_preview ();
  gtk_widget_set_hexpand (preview, TRUE);
  gtk_widget_set_vexpand (preview, TRUE);
  gtk_box_append (self->preview_box, preview);
}

/* --------------------------------------------------------------------------
 * Signal handlers — detail panel controls
 * -------------------------------------------------------------------------- */

static void
on_variant_changed (GObject    *obj,
                    GParamSpec *pspec,
                    gpointer    user_data)
{
  Gnome4themeselectorWindow *self = GNOME4THEMESELECTOR_WINDOW (user_data);

  if (self->updating_ui || self->previewed_group == NULL)
    return;

  guint idx = adw_combo_row_get_selected (self->variant_row);
  if (idx == GTK_INVALID_LIST_POSITION ||
      idx >= self->previewed_group->full_names->len)
    return;

  self->previewed_var_idx = idx;
  const char *name = g_ptr_array_index (self->previewed_group->full_names, idx);

  g_free (self->previewed_theme);
  self->previewed_theme = g_strdup (name);

  preview_theme_css (self, name);

  gtk_widget_set_sensitive (GTK_WIDGET (self->apply_button),
                            g_strcmp0 (name, self->applied_theme) != 0);
}

static void
on_accent_changed (GObject    *obj,
                   GParamSpec *pspec,
                   gpointer    user_data)
{
  Gnome4themeselectorWindow *self = GNOME4THEMESELECTOR_WINDOW (user_data);

  if (self->updating_ui)
    return;

  guint idx = adw_combo_row_get_selected (self->accent_row);
  if (idx == GTK_INVALID_LIST_POSITION || idx >= G_N_ELEMENTS (ACCENTS))
    return;

  GSettingsSchema *schema = NULL;
  g_object_get (self->desktop_settings, "settings-schema", &schema, NULL);
  if (g_settings_schema_has_key (schema, "accent-color"))
    g_settings_set_string (self->desktop_settings, "accent-color", ACCENTS[idx].id);
  g_settings_schema_unref (schema);
}

static void
on_dark_toggled (GObject    *obj,
                 GParamSpec *pspec,
                 gpointer    user_data)
{
  Gnome4themeselectorWindow *self = GNOME4THEMESELECTOR_WINDOW (user_data);

  if (self->updating_ui)
    return;

  gboolean on = adw_switch_row_get_active (self->dark_switch_row);
  g_settings_set_string (self->desktop_settings, "color-scheme",
                         on ? "prefer-dark" : "default");
}

static void
on_hc_toggled (GObject    *obj,
               GParamSpec *pspec,
               gpointer    user_data)
{
  Gnome4themeselectorWindow *self = GNOME4THEMESELECTOR_WINDOW (user_data);

  if (self->updating_ui)
    return;

  gboolean on = adw_switch_row_get_active (self->hc_switch_row);
  g_settings_set_boolean (self->a11y_settings, "high-contrast", on);
}

/* --------------------------------------------------------------------------
 * Compact card creation (no per-card dropdown — variant lives in detail panel)
 * -------------------------------------------------------------------------- */

static GtkWidget *
create_compact_card (ThemeGroup *group)
{
  const char *first = g_ptr_array_index (group->full_names, 0);

  GtkWidget *card       = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  GtkWidget *image_slot = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  GtkWidget *sep        = gtk_separator_new (GTK_ORIENTATION_HORIZONTAL);
  GtkWidget *label      = gtk_label_new (group->base_name);

  gtk_widget_add_css_class (card, "card");
  gtk_widget_set_overflow (card, GTK_OVERFLOW_HIDDEN);
  g_object_set_data (G_OBJECT (card), "group", group);

  gtk_widget_set_hexpand (image_slot, TRUE);
  gtk_widget_set_size_request (image_slot, -1, 72);
  gtk_box_append (GTK_BOX (image_slot), make_image_widget (first));
  gtk_box_append (GTK_BOX (card), image_slot);
  gtk_box_append (GTK_BOX (card), sep);

  gtk_label_set_ellipsize (GTK_LABEL (label), PANGO_ELLIPSIZE_END);
  gtk_label_set_max_width_chars (GTK_LABEL (label), 14);
  gtk_widget_set_margin_top (label, 6);
  gtk_widget_set_margin_bottom (label, group->full_names->len > 1 ? 2 : 6);
  gtk_widget_set_margin_start (label, 8);
  gtk_widget_set_margin_end (label, 8);
  gtk_widget_set_hexpand (label, TRUE);
  gtk_box_append (GTK_BOX (card), label);

  if (group->full_names->len > 1)
    {
      g_autofree char *txt =
        g_strdup_printf (ngettext ("%u variant", "%u variants", group->full_names->len),
                         group->full_names->len);
      GtkWidget *count = gtk_label_new (txt);
      gtk_widget_add_css_class (count, "caption");
      gtk_widget_add_css_class (count, "dim-label");
      gtk_widget_set_margin_bottom (count, 6);
      gtk_widget_set_margin_start (count, 8);
      gtk_widget_set_margin_end (count, 8);
      gtk_box_append (GTK_BOX (card), count);
    }

  return card;
}

/* --------------------------------------------------------------------------
 * Grid population
 * -------------------------------------------------------------------------- */

static void
populate_theme_grid (Gnome4themeselectorWindow *self)
{
  g_autofree char *restore = g_strdup (self->previewed_theme);
  g_autoptr(GPtrArray) flat = discover_themes ();

  /* Replace the owned groups array */
  g_clear_pointer (&self->theme_groups, g_ptr_array_unref);
  self->theme_groups  = group_themes (flat);
  self->previewed_group = NULL;

  int preselect_group = -1;
  int preselect_var   = 0;

  gtk_flow_box_remove_all (self->theme_grid);
  g_clear_pointer (&self->previewed_theme, g_free);
  gtk_widget_set_sensitive (GTK_WIDGET (self->apply_button), FALSE);

  for (guint i = 0; i < self->theme_groups->len; i++)
    {
      ThemeGroup *group = g_ptr_array_index (self->theme_groups, i);
      gtk_flow_box_append (self->theme_grid, create_compact_card (group));
    }

  /* Update count label */
  g_autofree char *count_text =
    g_strdup_printf (ngettext ("%u theme", "%u themes", self->theme_groups->len),
                     self->theme_groups->len);
  gtk_label_set_text (self->themes_count_label, count_text);

  /* Find which group/variant to restore */
  for (guint i = 0; i < self->theme_groups->len && preselect_group < 0; i++)
    {
      ThemeGroup *g = g_ptr_array_index (self->theme_groups, i);
      for (guint j = 0; j < g->full_names->len; j++)
        if (g_strcmp0 (g_ptr_array_index (g->full_names, j), restore) == 0)
          { preselect_group = (int) i; preselect_var = (int) j; break; }
    }

  if (preselect_group < 0)
    for (guint i = 0; i < self->theme_groups->len && preselect_group < 0; i++)
      {
        ThemeGroup *g = g_ptr_array_index (self->theme_groups, i);
        for (guint j = 0; j < g->full_names->len; j++)
          if (g_strcmp0 (g_ptr_array_index (g->full_names, j), self->applied_theme) == 0)
            { preselect_group = (int) i; preselect_var = (int) j; break; }
      }

  if (preselect_group >= 0)
    {
      GtkFlowBoxChild *child =
        gtk_flow_box_get_child_at_index (self->theme_grid, preselect_group);
      if (child != NULL)
        {
          ThemeGroup *group = g_ptr_array_index (self->theme_groups, (guint) preselect_group);
          self->previewed_group   = group;
          self->previewed_var_idx = (guint) preselect_var;
          const char *name        = g_ptr_array_index (group->full_names, (guint) preselect_var);
          self->previewed_theme   = g_strdup (name);

          gtk_flow_box_select_child (self->theme_grid, child);
          preview_theme_css (self, name);
          update_detail_panel (self);

          gtk_widget_set_sensitive (GTK_WIDGET (self->apply_button),
                                    g_strcmp0 (name, self->applied_theme) != 0);
        }
    }
  else
    {
      update_detail_panel (self);
    }
}

/* --------------------------------------------------------------------------
 * Signal handlers — grid & apply
 * -------------------------------------------------------------------------- */

static gboolean
on_refresh_timeout (gpointer user_data)
{
  Gnome4themeselectorWindow *self = GNOME4THEMESELECTOR_WINDOW (user_data);
  self->refresh_source = 0;
  populate_theme_grid (self);
  return G_SOURCE_REMOVE;
}

static void
on_themes_dir_changed (GFileMonitor      *monitor,
                       GFile             *file,
                       GFile             *other_file,
                       GFileMonitorEvent  event_type,
                       gpointer           user_data)
{
  Gnome4themeselectorWindow *self = GNOME4THEMESELECTOR_WINDOW (user_data);

  if (self->refresh_source != 0)
    g_source_remove (self->refresh_source);
  self->refresh_source = g_timeout_add (500, on_refresh_timeout, self);
}

static void
setup_dir_monitors (Gnome4themeselectorWindow *self)
{
  const char *home = g_get_home_dir ();
  g_autofree char *user_local  = g_build_filename (home, ".local", "share", "themes", NULL);
  g_autofree char *user_themes = g_build_filename (home, ".themes", NULL);
  const char *dirs[] = { user_local, user_themes, "/usr/share/themes", NULL };

  self->dir_monitors = g_ptr_array_new_with_free_func (g_object_unref);

  for (int i = 0; dirs[i] != NULL; i++)
    {
      g_autoptr(GFile) dir = g_file_new_for_path (dirs[i]);
      GFileMonitor *monitor =
        g_file_monitor_directory (dir, G_FILE_MONITOR_NONE, NULL, NULL);
      if (monitor != NULL)
        {
          g_signal_connect (monitor, "changed",
                            G_CALLBACK (on_themes_dir_changed), self);
          g_ptr_array_add (self->dir_monitors, monitor);
        }
    }
}

static void
on_theme_activated (GtkFlowBox      *box,
                    GtkFlowBoxChild *child,
                    gpointer         user_data)
{
  Gnome4themeselectorWindow *self = GNOME4THEMESELECTOR_WINDOW (user_data);
  GtkWidget  *card  = gtk_flow_box_child_get_child (child);
  ThemeGroup *group = g_object_get_data (G_OBJECT (card), "group");

  if (group == NULL)
    return;

  /* Re-selecting the same group: just refresh sensitivity */
  if (group == self->previewed_group)
    {
      gtk_widget_set_sensitive (GTK_WIDGET (self->apply_button),
                                g_strcmp0 (self->previewed_theme, self->applied_theme) != 0);
      return;
    }

  self->previewed_group   = group;
  self->previewed_var_idx = 0;

  const char *name = g_ptr_array_index (group->full_names, 0);
  g_free (self->previewed_theme);
  self->previewed_theme = g_strdup (name);

  preview_theme_css (self, name);
  update_detail_panel (self);

  gtk_widget_set_sensitive (GTK_WIDGET (self->apply_button),
                            g_strcmp0 (name, self->applied_theme) != 0);
}

static void
on_apply_clicked (GtkButton *button,
                  gpointer   user_data)
{
  Gnome4themeselectorWindow *self = GNOME4THEMESELECTOR_WINDOW (user_data);

  if (self->previewed_theme == NULL)
    return;

  g_settings_set_string (self->desktop_settings, "gtk-theme", self->previewed_theme);
  g_settings_set_string (self->app_settings, "selected-theme", self->previewed_theme);
  apply_gtk4_theme (self->previewed_theme);

  GTask *task = g_task_new (NULL, NULL, NULL, NULL);
  g_task_set_task_data (task, g_strdup (self->previewed_theme), g_free);
  g_task_run_in_thread (task, apply_flatpak_thread);
  g_object_unref (task);

  g_free (self->applied_theme);
  self->applied_theme = g_strdup (self->previewed_theme);

  gtk_widget_set_sensitive (GTK_WIDGET (self->apply_button), FALSE);
}

/* --------------------------------------------------------------------------
 * GObject boilerplate
 * -------------------------------------------------------------------------- */

static void
gnome4themeselector_window_dispose (GObject *object)
{
  Gnome4themeselectorWindow *self = GNOME4THEMESELECTOR_WINDOW (object);

  if (self->refresh_source != 0)
    {
      g_source_remove (self->refresh_source);
      self->refresh_source = 0;
    }
  if (self->preview_provider != NULL)
    {
      gtk_style_context_remove_provider_for_display (gdk_display_get_default (),
        GTK_STYLE_PROVIDER (self->preview_provider));
      g_clear_object (&self->preview_provider);
    }
  g_clear_pointer (&self->dir_monitors,  g_ptr_array_unref);
  g_clear_pointer (&self->theme_groups,  g_ptr_array_unref);
  g_clear_pointer (&self->previewed_theme, g_free);
  g_clear_pointer (&self->applied_theme,   g_free);
  g_clear_object (&self->desktop_settings);
  g_clear_object (&self->app_settings);
  g_clear_object (&self->a11y_settings);

  G_OBJECT_CLASS (gnome4themeselector_window_parent_class)->dispose (object);
}

static void
gnome4themeselector_window_class_init (Gnome4themeselectorWindowClass *klass)
{
  GObjectClass   *object_class = G_OBJECT_CLASS (klass);
  GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);

  object_class->dispose = gnome4themeselector_window_dispose;

  gtk_widget_class_set_template_from_resource (widget_class,
    "/org/aitonc/gnome4themeselector/gnome4themeselector-window.ui");

  gtk_widget_class_bind_template_child (widget_class, Gnome4themeselectorWindow, theme_grid);
  gtk_widget_class_bind_template_child (widget_class, Gnome4themeselectorWindow, apply_button);
  gtk_widget_class_bind_template_child (widget_class, Gnome4themeselectorWindow, themes_count_label);
  gtk_widget_class_bind_template_child (widget_class, Gnome4themeselectorWindow, detail_label);
  gtk_widget_class_bind_template_child (widget_class, Gnome4themeselectorWindow, preview_box);
  gtk_widget_class_bind_template_child (widget_class, Gnome4themeselectorWindow, variant_group);
  gtk_widget_class_bind_template_child (widget_class, Gnome4themeselectorWindow, variant_row);
  gtk_widget_class_bind_template_child (widget_class, Gnome4themeselectorWindow, accent_row);
  gtk_widget_class_bind_template_child (widget_class, Gnome4themeselectorWindow, dark_switch_row);
  gtk_widget_class_bind_template_child (widget_class, Gnome4themeselectorWindow, hc_switch_row);
}

static void
gnome4themeselector_window_init (Gnome4themeselectorWindow *self)
{
  gtk_widget_init_template (GTK_WIDGET (self));

  self->desktop_settings = g_settings_new ("org.gnome.desktop.interface");
  self->app_settings     = g_settings_new ("org.aitonc.gnome4themeselector");
  self->a11y_settings    = g_settings_new ("org.gnome.desktop.a11y.interface");
  self->applied_theme    = g_settings_get_string (self->desktop_settings, "gtk-theme");

  /* Populate accent-color dropdown */
  GtkStringList *accent_list = gtk_string_list_new (NULL);
  for (guint i = 0; i < G_N_ELEMENTS (ACCENTS); i++)
    gtk_string_list_append (accent_list, _(ACCENTS[i].label));
  adw_combo_row_set_model (self->accent_row, G_LIST_MODEL (accent_list));

  /* Sync accent dropdown with current system value */
  GSettingsSchema *schema = NULL;
  g_object_get (self->desktop_settings, "settings-schema", &schema, NULL);
  if (g_settings_schema_has_key (schema, "accent-color"))
    {
      g_autofree char *current_accent =
        g_settings_get_string (self->desktop_settings, "accent-color");
      for (guint i = 0; i < G_N_ELEMENTS (ACCENTS); i++)
        if (g_strcmp0 (current_accent, ACCENTS[i].id) == 0)
          {
            self->updating_ui = TRUE;
            adw_combo_row_set_selected (self->accent_row, i);
            self->updating_ui = FALSE;
            break;
          }
    }
  g_settings_schema_unref (schema);

  /* Sync dark-style switch */
  {
    g_autofree char *cs = g_settings_get_string (self->desktop_settings, "color-scheme");
    self->updating_ui = TRUE;
    adw_switch_row_set_active (self->dark_switch_row,
                               g_strcmp0 (cs, "prefer-dark") == 0);
    self->updating_ui = FALSE;
  }

  /* Sync high-contrast switch */
  {
    self->updating_ui = TRUE;
    adw_switch_row_set_active (self->hc_switch_row,
                               g_settings_get_boolean (self->a11y_settings, "high-contrast"));
    self->updating_ui = FALSE;
  }

  /* Hide variant group until a multi-variant theme is selected */
  gtk_widget_set_visible (GTK_WIDGET (self->variant_group), FALSE);

  /* Wire up signals */
  g_signal_connect (self->theme_grid,    "child-activated",
                    G_CALLBACK (on_theme_activated), self);
  g_signal_connect (self->apply_button,  "clicked",
                    G_CALLBACK (on_apply_clicked),   self);
  g_signal_connect (self->variant_row,   "notify::selected",
                    G_CALLBACK (on_variant_changed), self);
  g_signal_connect (self->accent_row,    "notify::selected",
                    G_CALLBACK (on_accent_changed),  self);
  g_signal_connect (self->dark_switch_row, "notify::active",
                    G_CALLBACK (on_dark_toggled),    self);
  g_signal_connect (self->hc_switch_row,   "notify::active",
                    G_CALLBACK (on_hc_toggled),      self);

  populate_theme_grid (self);
  setup_dir_monitors (self);
}
