#include "../tr_cursor_hash.h"
#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void setting(const char *path, const char *key, char *out, size_t cap) {
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[4096];
    while (fgets(line, sizeof(line), f)) {
        char *p = line;
        while (isspace((unsigned char)*p)) ++p;
        size_t n = strlen(key);
        if (strncmp(p, key, n)) continue;
        p += n;
        while (isspace((unsigned char)*p)) ++p;
        if (*p++ != '=') continue;
        while (isspace((unsigned char)*p) || *p == '\'' || *p == '"') ++p;
        p[strcspn(p, "\r\n\"'")] = 0;
        snprintf(out, cap, "%s", p);
        break;
    }
    fclose(f);
}

void tr_cursor_theme_settings(tr_cursor_theme_t *s) {
    memset(s, 0, sizeof(*s));
    const char *home = getenv("HOME"), *config = getenv("XDG_CONFIG_HOME");
    char root[4096], path[4096], size[32] = "";
    snprintf(root, sizeof(root), "%s", config ? config : "");
    if (!root[0]) snprintf(root, sizeof(root), "%s/.config", home ? home : "");
    const char *desktop = getenv("XDG_CURRENT_DESKTOP");
    bool kde = desktop && strstr(desktop, "KDE");
    const char *files[] = {"gtk-3.0/settings.ini", "gtk-4.0/settings.ini", "kcminputrc"};
    for (unsigned i = 0; i < 3; ++i) {
        unsigned index = kde ? (i == 0 ? 2 : i - 1) : i;
        snprintf(path, sizeof(path), "%.*s/%s", 4000, root, files[index]);
        if (!s->theme[0]) setting(path, index == 2 ? "cursorTheme" : "gtk-cursor-theme-name", s->theme, sizeof(s->theme));
        if (!size[0]) setting(path, index == 2 ? "cursorSize" : "gtk-cursor-theme-size", size, sizeof(size));
    }
    if (desktop && strstr(desktop, "GNOME") && !getenv("XCURSOR_THEME")) {
        FILE *f = popen("gsettings get org.gnome.desktop.interface cursor-theme 2>/dev/null", "r");
        if (f) {
            char value[256];
            if (fgets(value, sizeof(value), f)) {
                char *p = value + (value[0] == '\'');
                p[strcspn(p, "'\r\n")] = 0;
                if (*p) snprintf(s->theme, sizeof(s->theme), "%s", p);
            }
            pclose(f);
        }
        f = popen("gsettings get org.gnome.desktop.interface cursor-size 2>/dev/null", "r");
        if (f) {
            if (!fgets(size, sizeof(size), f)) size[0] = '\0';
            pclose(f);
        }
    }
    const char *theme = getenv("XCURSOR_THEME"), *env_size = getenv("XCURSOR_SIZE");
    if (theme && *theme) snprintf(s->theme, sizeof(s->theme), "%s", theme);
    if (!s->theme[0]) snprintf(s->theme, sizeof(s->theme), "default");
    s->size = (unsigned)strtoul(env_size ? env_size : size, NULL, 10);
    if (!s->size) s->size = 24;
    const char *paths = getenv("XCURSOR_PATH"), *data = getenv("XDG_DATA_HOME");
    if (paths && *paths) snprintf(s->paths, sizeof(s->paths), "%s", paths);
    else {
        char local[1024];
        if (data && *data) snprintf(local, sizeof(local), "%s/icons", data);
        else snprintf(local, sizeof(local), "%s/.local/share/icons", home ? home : "");
        snprintf(s->paths, sizeof(s->paths), "%s:%s/.icons", local, home ? home : "");
        char dirs[2048];
        const char *env_dirs = getenv("XDG_DATA_DIRS");
        snprintf(dirs, sizeof(dirs), "%s", env_dirs ? env_dirs : "/usr/local/share:/usr/share");
        char *save = NULL;
        for (char *dir = strtok_r(dirs, ":", &save); dir; dir = strtok_r(NULL, ":", &save)) {
            size_t len = strlen(s->paths);
            snprintf(s->paths + len, sizeof(s->paths) - len, ":%s/icons", dir);
        }
        size_t len = strlen(s->paths);
        snprintf(s->paths + len, sizeof(s->paths) - len, ":/usr/share/pixmaps");
    }
}

static const struct { const char *names; uint8_t shape; } aliases[] = {
    {"default,left_ptr,arrow,top_left_arrow", 0}, {"none", 1},
    {"text,xterm,ibeam", 2}, {"pointer,hand2,hand1,pointing_hand", 3},
    {"ew-resize,sb_h_double_arrow,h_double_arrow,size_hor", 4},
    {"ns-resize,sb_v_double_arrow,v_double_arrow,size_ver", 5},
    {"nwse-resize,bd_double_arrow,size_fdiag,top_left_corner,bottom_right_corner", 6},
    {"nesw-resize,fd_double_arrow,size_bdiag,top_right_corner,bottom_left_corner", 7},
    {"move,fleur,size_all,all-scroll", 8}, {"wait,watch", 9},
    {"progress,left_ptr_watch,half-busy", 10}, {"crosshair,cross,tcross", 11},
    {"not-allowed,forbidden,crossed_circle,no-drop", 12},
    {"grab,openhand,open_hand", 13}, {"grabbing,closedhand,closed_hand", 14},
    {"zoom-in", 15}, {"zoom-out", 16}, {"context-menu", 17},
    {"copy,dnd-copy", 18}, {"alias,dnd-link", 19},
    {"col-resize,split_h", 20}, {"row-resize,split_v", 21}
};

static void load_theme(tr_cursor_hash_t *table, const char *paths, const char *theme,
                       unsigned depth) {
    if (depth > 8 || !*theme || strchr(theme, '/')) return;
    char roots[4096];
    snprintf(roots, sizeof(roots), "%s", paths);
    char *save = NULL;
    for (char *root = strtok_r(roots, ":", &save); root; root = strtok_r(NULL, ":", &save)) {
        char path[8192];
        for (unsigned i = 0; i < sizeof(aliases) / sizeof(aliases[0]); ++i) {
            char names[256];
            snprintf(names, sizeof(names), "%s", aliases[i].names);
            char *ns = NULL;
            for (char *name = strtok_r(names, ",", &ns); name; name = strtok_r(NULL, ",", &ns)) {
                snprintf(path, sizeof(path), "%s/%s/cursors/%s", root, theme, name);
                tr_cursor_hash_file(table, path, aliases[i].shape);
            }
        }
    }
    snprintf(roots, sizeof(roots), "%s", paths);
    save = NULL;
    for (char *root = strtok_r(roots, ":", &save); root; root = strtok_r(NULL, ":", &save)) {
        char path[8192], inherits[1024] = "";
        snprintf(path, sizeof(path), "%s/%s/index.theme", root, theme);
        setting(path, "Inherits", inherits, sizeof(inherits));
        char *is = NULL;
        for (char *name = strtok_r(inherits, ",;", &is); name; name = strtok_r(NULL, ",;", &is))
            load_theme(table, paths, name, depth + 1);
    }
}

void tr_cursor_hash_load(tr_cursor_hash_t *table, const tr_cursor_theme_t *s) {
    memset(table, 0, sizeof(*table));
    load_theme(table, s->paths, s->theme, 0);
    const char *fallbacks[] = {"default", "Adwaita", "breeze_cursors"};
    for (unsigned i = 0; i < 3; ++i) load_theme(table, s->paths, fallbacks[i], 0);
    char roots[4096];
    snprintf(roots, sizeof(roots), "%s", s->paths);
    char *save = NULL;
    for (char *root = strtok_r(roots, ":", &save); root; root = strtok_r(NULL, ":", &save)) {
        DIR *dir = opendir(root);
        if (!dir) continue;
        struct dirent *entry;
        while ((entry = readdir(dir)))
            if (!strncmp(entry->d_name, "Bibata", 6)) load_theme(table, s->paths, entry->d_name, 0);
        closedir(dir);
    }
}
