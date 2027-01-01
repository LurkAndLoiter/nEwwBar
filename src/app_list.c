#include <gio/gio.h>
#include <gtk/gtk.h>
#include <json-glib/json-glib.h>
#include <string.h>

static char *paintable_path(GtkIconTheme *theme, const char *name, int size) {
  GtkIconPaintable *paintable = gtk_icon_theme_lookup_icon(
      theme, name, NULL, size, 1, GTK_TEXT_DIR_NONE, GTK_ICON_LOOKUP_NONE);
  if (!paintable)
    return NULL;

  GFile *file = gtk_icon_paintable_get_file(paintable);
  char *path = file ? g_file_get_path(file) : NULL;
  g_object_unref(paintable);
  return path;
}

static gboolean has_svg_suffix(const char *path) {
  return path && g_ascii_strcasecmp(path + strlen(path) - 4, ".svg") == 0;
}

/* Returns an allocated path, or NULL. */
static char *resolve_icon_path(GIcon *icon, GtkIconTheme *theme) {
  if (!icon)
    return NULL;

  if (G_IS_FILE_ICON(icon))
    return g_file_get_path(g_file_icon_get_file(G_FILE_ICON(icon)));

  if (!G_IS_THEMED_ICON(icon))
    return NULL;

  const char *const *names = g_themed_icon_get_names(G_THEMED_ICON(icon));
  const int fixed_sizes[] = {512, 256, 128, 96, 64, 48, 32, 24, 16};

  for (gsize i = 0; names[i]; i++) {
      if (!gtk_icon_theme_has_icon(theme, names[i]))
          continue;

      char *path = paintable_path(theme, names[i], 1024);
      if (has_svg_suffix(path))
          return path;
      g_free(path);
  }

  for (gsize i = 0; names[i]; i++) {
      if (!gtk_icon_theme_has_icon(theme, names[i]))
          continue;

      for (gsize j = 0; j < G_N_ELEMENTS(fixed_sizes); j++) {
          char *path = paintable_path(theme, names[i], fixed_sizes[j]);
          if (path)
              return path;
      }
  }

  return NULL;
}

static gint compare_apps_by_display_name(gconstpointer a, gconstpointer b) {
  const char *name_a = g_app_info_get_display_name(G_APP_INFO((gpointer)a));
  const char *name_b = g_app_info_get_display_name(G_APP_INFO((gpointer)b));

  return g_utf8_collate(name_a, name_b);
}

int main(void) {
  gtk_init();

  GtkIconTheme *theme =
      gtk_icon_theme_get_for_display(gdk_display_get_default());
  GList *apps = g_app_info_get_all();
  apps = g_list_sort(apps, compare_apps_by_display_name);

  JsonBuilder *builder = json_builder_new();
  json_builder_begin_array(builder);

  guint group_count = 0;
  gboolean group_open = FALSE;

  for (GList *node = apps; node; node = node->next) {
    GAppInfo *app = G_APP_INFO(node->data);

    if (!g_app_info_should_show(app))
      continue;

    if (!group_open) {
      json_builder_begin_array(builder);
      group_open = TRUE;
      group_count = 0;
    }

    char *icon_path = resolve_icon_path(g_app_info_get_icon(app), theme);
    const char *description = g_app_info_get_description(app);
    const char *display_name = g_app_info_get_display_name(app);
    const char *commandline = g_app_info_get_commandline(app);

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "name");
    json_builder_add_string_value(builder, display_name ? display_name : "");

    json_builder_set_member_name(builder, "exec");
    json_builder_add_string_value(builder, commandline ? commandline : "");

    json_builder_set_member_name(builder, "tooltip");
    if (description)
      json_builder_add_string_value(builder, description);
    else
      json_builder_add_null_value(builder);

    json_builder_set_member_name(builder, "icon");
    if (icon_path)
      json_builder_add_string_value(builder, icon_path);
    else
      json_builder_add_null_value(builder);

    json_builder_end_object(builder);
    g_free(icon_path);

    if (++group_count == 5) {
      json_builder_end_array(builder);
      group_open = FALSE;
    }
  }

  if (group_open)
    json_builder_end_array(builder);

  json_builder_end_array(builder);

  JsonGenerator *generator = json_generator_new();
  JsonNode *root = json_builder_get_root(builder);
  json_generator_set_root(generator, root);
  json_generator_set_pretty(generator, TRUE);
  char *json = json_generator_to_data(generator, NULL);
  puts(json);

  g_free(json);
  json_node_free(root);
  g_object_unref(generator);
  g_object_unref(builder);
  g_list_free_full(apps, g_object_unref);
  return 0;
}
