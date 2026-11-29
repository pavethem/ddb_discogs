/*
    Discogs Tagger plugin for DeaDBeeF
    Copyright (C) 2026 pavethem

    This software is provided 'as-is', without any express or implied
    warranty.  In no event will the authors be held liable for any damages
    arising from the use of this software.

    Permission is granted to anyone to use this software for any purpose,
    including commercial applications, and to alter it and redistribute it
    freely, subject to the following restrictions:

    1. The origin of this software must not be misrepresented; you must not
     claim that you wrote the original software. If you use this software
     in a product, an acknowledgment in the product documentation would be
     appreciated but is not required.

    2. Altered source versions must be plainly marked as such, and must not be
     misrepresented as being the original software.

    3. This notice may not be removed or altered from any source distribution.
*/

#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <curl/curl.h>
#include <jansson.h>
#include <gtk/gtk.h>

#define DDB_API_LEVEL 11
#define DDB_WARN_DEPRECATED 1
#include <deadbeef/deadbeef.h>
#include <deadbeef/gtkui_api.h>

//#define trace(...) { fprintf (stderr, __VA_ARGS__); }
#define trace(fmt, ...)

#define DG_API_URL "https://api.discogs.com"
#define DG_USER_AGENT "DeaDBeeF-DiscogsTagger/1.0"
#define DG_MAX_RESPONSE_SIZE (16 * 1024 * 1024)

enum {
    DG_GENRE_GENRES = 0,
    DG_GENRE_STYLES = 1,
    DG_GENRE_BOTH = 2,
};

static DB_functions_t *deadbeef;
static ddb_gtkui_t *gtkui_plugin;

// MARK: - Release model

typedef struct {
    char *position;
    char *title;
    char *artist; // NULL: use the release artist
    char *duration;
    int disc;
    int track;
} dg_track_t;

typedef struct {
    gint64 id;
    gint64 master_id;
    char *title;
    char *artist;
    char *year;
    char *released;
    char *country;
    char *format;
    char *media;
    GPtrArray *labels;
    GPtrArray *catnos;
    GPtrArray *genres;
    GPtrArray *styles;
    dg_track_t *tracks;
    int num_tracks;
    int num_discs;
    int *disc_track_counts; // indexed by disc - 1
} dg_release_t;

static void
dg_release_free (dg_release_t *r) {
    if (!r) {
        return;
    }
    for (int i = 0; i < r->num_tracks; i++) {
        g_free (r->tracks[i].position);
        g_free (r->tracks[i].title);
        g_free (r->tracks[i].artist);
        g_free (r->tracks[i].duration);
    }
    g_free (r->tracks);
    g_free (r->disc_track_counts);
    g_free (r->title);
    g_free (r->artist);
    g_free (r->year);
    g_free (r->released);
    g_free (r->country);
    g_free (r->format);
    g_free (r->media);
    g_ptr_array_unref (r->labels);
    g_ptr_array_unref (r->catnos);
    g_ptr_array_unref (r->genres);
    g_ptr_array_unref (r->styles);
    g_free (r);
}

static const char *
dg_json_str (json_t *obj, const char *key) {
    const char *s = json_string_value (json_object_get (obj, key));
    return s ? s : "";
}

// Discogs disambiguates artists and labels with a numeric suffix: "Nirvana (2)"
static char *
dg_clean_name (const char *name) {
    size_t len = strlen (name);
    if (len >= 4 && name[len - 1] == ')') {
        size_t i = len - 2;
        while (i > 0 && isdigit ((unsigned char)name[i])) {
            i--;
        }
        if (i < len - 2 && i >= 1 && name[i] == '(' && name[i - 1] == ' ') {
            return g_strndup (name, i - 1);
        }
    }
    return g_strdup (name);
}

static char *
dg_join_artists (json_t *artists) {
    if (!json_is_array (artists) || json_array_size (artists) == 0) {
        return NULL;
    }
    int use_anv = deadbeef->conf_get_int ("discogs.use_anv", 0);
    size_t count = json_array_size (artists);
    GString *s = g_string_new (NULL);
    size_t i;
    json_t *a;
    json_array_foreach (artists, i, a) {
        const char *name = dg_json_str (a, "name");
        const char *anv = dg_json_str (a, "anv");
        if (use_anv && *anv) {
            name = anv;
        }
        char *clean = dg_clean_name (name);
        g_string_append (s, clean);
        g_free (clean);

        if (i + 1 < count) {
            char *join = g_strstrip (g_strdup (dg_json_str (a, "join")));
            if (!*join || !strcmp (join, ",")) {
                g_string_append (s, ", ");
            }
            else {
                g_string_append_printf (s, " %s ", join);
            }
            g_free (join);
        }
    }
    return g_string_free (s, FALSE);
}

static void
dg_add_unique (GPtrArray *arr, const char *value) {
    if (!value || !*value) {
        return;
    }
    for (guint i = 0; i < arr->len; i++) {
        if (!strcmp (g_ptr_array_index (arr, i), value)) {
            return;
        }
    }
    g_ptr_array_add (arr, g_strdup (value));
}

static GPtrArray *
dg_string_array (json_t *arr) {
    GPtrArray *res = g_ptr_array_new_with_free_func (g_free);
    size_t i;
    json_t *v;
    json_array_foreach (arr, i, v) {
        dg_add_unique (res, json_string_value (v));
    }
    return res;
}

// "CD2-5", "2-05", "2.5" -> 2. Vinyl sides ("A1") and plain numbers -> 0 (unknown).
static int
dg_parse_disc (const char *pos) {
    const char *p = pos;
    while (*p && isalpha ((unsigned char)*p)) {
        p++;
    }
    if (!isdigit ((unsigned char)*p)) {
        return 0;
    }
    char *end;
    long d = strtol (p, &end, 10);
    if ((*end == '-' || *end == '.') && end[1] && d > 0 && d < 1000) {
        return (int)d;
    }
    return 0;
}

static void
dg_add_track (dg_release_t *r, json_t *t, int *disc) {
    const char *position = dg_json_str (t, "position");
    int d = dg_parse_disc (position);
    if (d > 0) {
        *disc = d;
    }

    r->tracks = g_renew (dg_track_t, r->tracks, r->num_tracks + 1);
    dg_track_t *tr = &r->tracks[r->num_tracks++];
    tr->position = g_strdup (position);
    tr->title = g_strdup (dg_json_str (t, "title"));
    tr->artist = dg_join_artists (json_object_get (t, "artists"));
    tr->duration = g_strdup (dg_json_str (t, "duration"));
    tr->disc = *disc;

    if (*disc > r->num_discs) {
        r->disc_track_counts = g_renew (int, r->disc_track_counts, *disc);
        for (int i = r->num_discs; i < *disc; i++) {
            r->disc_track_counts[i] = 0;
        }
        r->num_discs = *disc;
    }
    tr->track = ++r->disc_track_counts[*disc - 1];
}

static dg_release_t *
dg_release_parse (json_t *root) {
    if (!json_is_object (root) || !json_is_integer (json_object_get (root, "id"))) {
        return NULL;
    }

    dg_release_t *r = g_new0 (dg_release_t, 1);
    r->id = json_integer_value (json_object_get (root, "id"));
    r->master_id = json_integer_value (json_object_get (root, "master_id"));
    r->title = g_strdup (dg_json_str (root, "title"));
    r->artist = dg_join_artists (json_object_get (root, "artists"));
    if (!r->artist) {
        r->artist = g_strdup ("");
    }

    json_int_t year = json_integer_value (json_object_get (root, "year"));
    r->year = year > 0 ? g_strdup_printf ("%d", (int)year) : g_strdup ("");

    // "1997-05-21", "1997-05-00", "1997-00-00" or "1997"
    char *released = g_strdup (dg_json_str (root, "released"));
    char *zero_part;
    while ((zero_part = g_strrstr (released, "-00")) && zero_part[3] == 0) {
        *zero_part = 0;
    }
    r->released = released;
    if (!*r->year && strlen (released) >= 4) {
        g_free (r->year);
        r->year = g_strndup (released, 4);
    }

    r->country = g_strdup (dg_json_str (root, "country"));

    r->labels = g_ptr_array_new_with_free_func (g_free);
    r->catnos = g_ptr_array_new_with_free_func (g_free);
    size_t i;
    json_t *v;
    json_array_foreach (json_object_get (root, "labels"), i, v) {
        char *name = dg_clean_name (dg_json_str (v, "name"));
        dg_add_unique (r->labels, name);
        g_free (name);
        const char *catno = dg_json_str (v, "catno");
        if (g_ascii_strcasecmp (catno, "none")) {
            dg_add_unique (r->catnos, catno);
        }
    }

    r->genres = dg_string_array (json_object_get (root, "genres"));
    r->styles = dg_string_array (json_object_get (root, "styles"));

    json_t *fmt = json_array_get (json_object_get (root, "formats"), 0);
    r->media = g_strdup (dg_json_str (fmt, "name"));
    GString *format = g_string_new (r->media);
    json_array_foreach (json_object_get (fmt, "descriptions"), i, v) {
        g_string_append_printf (format, ", %s", json_string_value (v) ?: "");
    }
    r->format = g_string_free (format, FALSE);

    int disc = 1;
    json_t *t;
    json_array_foreach (json_object_get (root, "tracklist"), i, t) {
        const char *type = dg_json_str (t, "type_");
        // "heading" entries are section titles, not tracks.
        // An "index" track is a single track made of several sub tracks (e.g. a suite).
        if (*type && strcmp (type, "track") && strcmp (type, "index")) {
            continue;
        }
        dg_add_track (r, t, &disc);
    }

    return r;
}

// MARK: - HTTP

typedef struct {
    char *data;
    size_t size;
} dg_buffer_t;

static size_t
dg_curl_write (char *ptr, size_t size, size_t nmemb, void *user_data) {
    dg_buffer_t *buf = user_data;
    size_t n = size * nmemb;
    if (buf->size + n > DG_MAX_RESPONSE_SIZE) {
        return 0;
    }
    char *data = realloc (buf->data, buf->size + n + 1);
    if (!data) {
        return 0;
    }
    memcpy (data + buf->size, ptr, n);
    buf->size += n;
    data[buf->size] = 0;
    buf->data = data;
    return n;
}

// Returns the response body (free with free()), or NULL with *error set (free with g_free()).
static char *
dg_http_get (const char *url, const char *token, char **error) {
    CURL *curl = curl_easy_init ();
    if (!curl) {
        *error = g_strdup ("Failed to initialize libcurl");
        return NULL;
    }

    dg_buffer_t buf = { 0 };
    struct curl_slist *headers = NULL;
    char *auth = g_strdup_printf ("Authorization: Discogs token=%s", token);
    headers = curl_slist_append (headers, auth);
    headers = curl_slist_append (headers, "Accept: application/vnd.discogs.v2.discogs+json");

    curl_easy_setopt (curl, CURLOPT_URL, url);
    curl_easy_setopt (curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt (curl, CURLOPT_USERAGENT, DG_USER_AGENT);
    curl_easy_setopt (curl, CURLOPT_WRITEFUNCTION, dg_curl_write);
    curl_easy_setopt (curl, CURLOPT_WRITEDATA, &buf);
    curl_easy_setopt (curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt (curl, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt (curl, CURLOPT_TIMEOUT, 60L);
    curl_easy_setopt (curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt (curl, CURLOPT_ACCEPT_ENCODING, "");

    CURLcode res = curl_easy_perform (curl);
    long status = 0;
    curl_easy_getinfo (curl, CURLINFO_RESPONSE_CODE, &status);

    curl_slist_free_all (headers);
    g_free (auth);
    curl_easy_cleanup (curl);

    if (res != CURLE_OK) {
        *error = g_strdup_printf ("Network error: %s", curl_easy_strerror (res));
        free (buf.data);
        return NULL;
    }
    if (status != 200) {
        switch (status) {
        case 401:
            *error = g_strdup ("Discogs rejected the access token. Check it in Preferences > Plugins > Discogs Tagger.");
            break;
        case 404:
            *error = g_strdup ("Not found on Discogs.");
            break;
        case 429:
            *error = g_strdup ("Too many requests. Discogs allows 60 per minute, wait a moment and try again.");
            break;
        default:
            *error = g_strdup_printf ("Discogs returned HTTP error %ld.", status);
            break;
        }
        free (buf.data);
        return NULL;
    }
    if (!buf.data) {
        *error = g_strdup ("Discogs returned an empty response.");
    }
    return buf.data;
}

// MARK: - Dialog state

enum {
    RES_COL_ID,
    RES_COL_TITLE,
    RES_COL_YEAR,
    RES_COL_COUNTRY,
    RES_COL_FORMAT,
    RES_COL_LABEL,
    RES_COL_CATNO,
    RES_NUM_COLS
};

enum {
    MAP_COL_POSITION,
    MAP_COL_NUMBER,
    MAP_COL_TITLE,
    MAP_COL_ARTIST,
    MAP_COL_DURATION,
    MAP_COL_FILE,
    MAP_COL_FILE_DURATION,
    MAP_NUM_COLS
};

typedef struct {
    int refc;
    int closed;
    int writing;

    GtkWidget *window;
    GtkWidget *search_entry;
    GtkWidget *search_button;
    GtkWidget *results_view;
    GtkListStore *results_store;
    GtkWidget *release_label;
    GtkWidget *mapping_view;
    GtkListStore *mapping_store;
    GtkWidget *up_button;
    GtkWidget *down_button;
    GtkWidget *status_label;
    GtkWidget *write_button;

    // Files to tag, in playlist order
    DB_playItem_t **files;
    int num_files;

    // Mapping rows: slots[i] is the file assigned to release track i (rows past num_tracks have no track).
    DB_playItem_t **slots;
    int num_slots;

    dg_release_t *release;

    int search_gen;
    int release_gen;
    guint load_timeout;
} dg_dialog_t;

static void
dg_dialog_ref (dg_dialog_t *dlg) {
    dlg->refc++;
}

static void
dg_dialog_unref (dg_dialog_t *dlg) {
    if (--dlg->refc > 0) {
        return;
    }
    for (int i = 0; i < dlg->num_files; i++) {
        deadbeef->pl_item_unref (dlg->files[i]);
    }
    g_free (dlg->files);
    g_free (dlg->slots);
    dg_release_free (dlg->release);
    g_free (dlg);
}

static void
dg_set_status (dg_dialog_t *dlg, const char *text) {
    gtk_label_set_text (GTK_LABEL (dlg->status_label), text ? text : "");
}

static char *
dg_get_token (void) {
    char token[200];
    deadbeef->conf_get_str ("discogs.token", "", token, sizeof (token));
    return g_strstrip (g_strdup (token));
}

// MARK: - Requests

typedef enum {
    DG_REQUEST_SEARCH,
    DG_REQUEST_RELEASE,
} dg_request_kind_t;

typedef struct {
    dg_dialog_t *dlg;
    dg_request_kind_t kind;
    int gen;
    char *url;
    char *token;
    char *body;
    char *error;
} dg_request_t;

static gboolean dg_request_done (void *ctx);

static void
dg_request_worker (void *ctx) {
    dg_request_t *req = ctx;
    req->body = dg_http_get (req->url, req->token, &req->error);
    g_idle_add (dg_request_done, req);
}

static void
dg_start_request (dg_dialog_t *dlg, dg_request_kind_t kind, int gen, char *url) {
    char *token = dg_get_token ();
    if (!*token) {
        g_free (token);
        g_free (url);
        dg_set_status (dlg, "Set your Discogs personal access token in Preferences > Plugins > Discogs Tagger. "
                            "You can create one at discogs.com/settings/developers.");
        return;
    }

    dg_request_t *req = g_new0 (dg_request_t, 1);
    req->dlg = dlg;
    req->kind = kind;
    req->gen = gen;
    req->url = url;
    req->token = token;
    dg_dialog_ref (dlg);

    intptr_t tid = deadbeef->thread_start (dg_request_worker, req);
    if (!tid) {
        req->error = g_strdup ("Failed to start a thread");
        g_idle_add (dg_request_done, req);
        return;
    }
    deadbeef->thread_detach (tid);
}

// Accepts "r123", "[r123]", a discogs.com release URL, or a bare number with at least 5 digits
// (shorter numbers are more likely album titles like "1999" or "21").
// Returns 0 if the text isn't a release reference.
static gint64
dg_parse_release_ref (const char *text) {
    const char *p = strstr (text, "/release/");
    if (p) {
        p += strlen ("/release/");
    }
    else {
        p = text;
        while (*p == ' ' || *p == '[') {
            p++;
        }
        int prefixed = 0;
        if (*p == 'r' || *p == 'R') {
            prefixed = 1;
            p++;
        }
        const char *q = p;
        while (isdigit ((unsigned char)*q)) {
            q++;
        }
        size_t digits = q - p;
        while (*q == ' ' || *q == ']') {
            q++;
        }
        if (*q || (!prefixed && digits < 5)) {
            return 0;
        }
    }
    if (!isdigit ((unsigned char)*p)) {
        return 0;
    }
    return g_ascii_strtoll (p, NULL, 10);
}

static void
dg_load_release (dg_dialog_t *dlg, gint64 id) {
    dlg->release_gen++;
    dg_set_status (dlg, "Loading release…");
    dg_start_request (dlg, DG_REQUEST_RELEASE, dlg->release_gen,
                      g_strdup_printf (DG_API_URL "/releases/%" G_GINT64_FORMAT, id));
}

static void
dg_search (dg_dialog_t *dlg) {
    const char *text = gtk_entry_get_text (GTK_ENTRY (dlg->search_entry));
    char *query = g_strstrip (g_strdup (text));
    if (!*query) {
        g_free (query);
        return;
    }

    gint64 id = dg_parse_release_ref (query);
    if (id > 0) {
        g_free (query);
        dlg->search_gen++;
        gtk_list_store_clear (dlg->results_store);
        dg_load_release (dlg, id);
        return;
    }

    char *escaped = g_uri_escape_string (query, NULL, FALSE);
    char *url = g_strdup_printf (DG_API_URL "/database/search?type=release&per_page=100&q=%s", escaped);
    g_free (escaped);
    g_free (query);

    dlg->search_gen++;
    gtk_list_store_clear (dlg->results_store);
    dg_set_status (dlg, "Searching…");
    dg_start_request (dlg, DG_REQUEST_SEARCH, dlg->search_gen, url);
}

static char *
dg_join_json_strings (json_t *arr, const char *sep) {
    GPtrArray *items = dg_string_array (arr);
    g_ptr_array_add (items, NULL);
    char *res = g_strjoinv (sep, (char **)items->pdata);
    g_ptr_array_unref (items);
    return res;
}

static void
dg_show_search_results (dg_dialog_t *dlg, json_t *root) {
    json_t *results = json_object_get (root, "results");
    size_t i;
    json_t *r;
    int count = 0;
    json_array_foreach (results, i, r) {
        json_int_t id = json_integer_value (json_object_get (r, "id"));
        if (id <= 0) {
            continue;
        }
        char *format = dg_join_json_strings (json_object_get (r, "format"), ", ");
        json_t *labels = json_object_get (r, "label");
        char *label = dg_clean_name (json_string_value (json_array_get (labels, 0)) ?: "");

        GtkTreeIter iter;
        gtk_list_store_append (dlg->results_store, &iter);
        gtk_list_store_set (dlg->results_store, &iter,
                            RES_COL_ID, (gint64)id,
                            RES_COL_TITLE, dg_json_str (r, "title"),
                            RES_COL_YEAR, dg_json_str (r, "year"),
                            RES_COL_COUNTRY, dg_json_str (r, "country"),
                            RES_COL_FORMAT, format,
                            RES_COL_LABEL, label,
                            RES_COL_CATNO, dg_json_str (r, "catno"),
                            -1);
        g_free (format);
        g_free (label);
        count++;
    }

    if (count == 0) {
        dg_set_status (dlg, "No releases found. Try fewer words, or paste a Discogs release URL.");
        return;
    }
    char *status = g_strdup_printf ("%d releases found. Select one to see its tracklist.", count);
    dg_set_status (dlg, status);
    g_free (status);
}

static char *
dg_format_duration (float sec) {
    if (sec < 0) {
        return g_strdup ("");
    }
    int total = (int)(sec + 0.5f);
    if (total >= 3600) {
        return g_strdup_printf ("%d:%02d:%02d", total / 3600, (total / 60) % 60, total % 60);
    }
    return g_strdup_printf ("%d:%02d", total / 60, total % 60);
}

static char *
dg_file_display_name (DB_playItem_t *it) {
    deadbeef->pl_lock ();
    const char *uri = deadbeef->pl_find_meta (it, ":URI");
    char *name = g_path_get_basename (uri ? uri : "");
    deadbeef->pl_unlock ();
    return name;
}

static void
dg_refresh_mapping (dg_dialog_t *dlg) {
    gtk_list_store_clear (dlg->mapping_store);
    dg_release_t *r = dlg->release;
    if (!r) {
        return;
    }

    for (int i = 0; i < dlg->num_slots; i++) {
        dg_track_t *t = i < r->num_tracks ? &r->tracks[i] : NULL;
        DB_playItem_t *it = dlg->slots[i];

        char number[32] = "";
        if (t) {
            if (r->num_discs > 1) {
                snprintf (number, sizeof (number), "%d-%02d", t->disc, t->track);
            }
            else {
                snprintf (number, sizeof (number), "%02d", t->track);
            }
        }

        char *file = it ? dg_file_display_name (it) : g_strdup (t ? "(not tagged)" : "");
        char *file_duration = it ? dg_format_duration (deadbeef->pl_get_item_duration (it)) : g_strdup ("");
        if (it && !t) {
            char *s = g_strdup_printf ("%s (no Discogs track, not tagged)", file);
            g_free (file);
            file = s;
        }

        GtkTreeIter iter;
        gtk_list_store_append (dlg->mapping_store, &iter);
        gtk_list_store_set (dlg->mapping_store, &iter,
                            MAP_COL_POSITION, t ? t->position : "",
                            MAP_COL_NUMBER, number,
                            MAP_COL_TITLE, t ? t->title : "",
                            MAP_COL_ARTIST, t ? (t->artist ? t->artist : r->artist) : "",
                            MAP_COL_DURATION, t ? t->duration : "",
                            MAP_COL_FILE, file,
                            MAP_COL_FILE_DURATION, file_duration,
                            -1);
        g_free (file);
        g_free (file_duration);
    }
}

static void
dg_show_release (dg_dialog_t *dlg, dg_release_t *r) {
    dg_release_free (dlg->release);
    dlg->release = r;

    // Assign files to release tracks in playlist order. The user can move them with the Up/Down buttons.
    dlg->num_slots = MAX (dlg->num_files, r->num_tracks);
    g_free (dlg->slots);
    dlg->slots = g_new0 (DB_playItem_t *, dlg->num_slots);
    for (int i = 0; i < dlg->num_files; i++) {
        dlg->slots[i] = dlg->files[i];
    }
    dg_refresh_mapping (dlg);

    GPtrArray *genres = deadbeef->conf_get_int ("discogs.genre_mode", DG_GENRE_GENRES) == DG_GENRE_STYLES ? r->styles : r->genres;
    g_ptr_array_add (r->labels, NULL);
    char *labels = g_strjoinv (", ", (char **)r->labels->pdata);
    g_ptr_array_remove_index (r->labels, r->labels->len - 1);
    g_ptr_array_add (genres, NULL);
    char *genre = g_strjoinv (", ", (char **)genres->pdata);
    g_ptr_array_remove_index (genres, genres->len - 1);

    char *markup = g_markup_printf_escaped ("<b>%s – %s</b>  (%s)\n%s %s · %s · %s · %s · Discogs release %" G_GINT64_FORMAT,
                                            r->artist, r->title, r->year, labels,
                                            r->catnos->len ? (char *)g_ptr_array_index (r->catnos, 0) : "",
                                            r->format, r->country, genre, r->id);
    gtk_label_set_markup (GTK_LABEL (dlg->release_label), markup);
    g_free (markup);
    g_free (labels);
    g_free (genre);

    char *status;
    if (dlg->num_files == r->num_tracks) {
        status = g_strdup_printf ("%d tracks. Check the mapping, then click Write Tags.", r->num_tracks);
    }
    else {
        status = g_strdup_printf ("The release has %d tracks, but %d files are selected. Use Up/Down to fix the mapping.",
                                  r->num_tracks, dlg->num_files);
    }
    dg_set_status (dlg, status);
    g_free (status);
    gtk_widget_set_sensitive (dlg->write_button, TRUE);
}

static gboolean
dg_request_done (void *ctx) {
    dg_request_t *req = ctx;
    dg_dialog_t *dlg = req->dlg;

    int current = req->kind == DG_REQUEST_SEARCH ? dlg->search_gen : dlg->release_gen;
    if (!dlg->closed && req->gen == current) {
        if (req->error) {
            dg_set_status (dlg, req->error);
        }
        else {
            json_error_t err;
            json_t *root = json_loads (req->body, 0, &err);
            if (!root) {
                dg_set_status (dlg, "Discogs returned invalid data.");
            }
            else if (req->kind == DG_REQUEST_SEARCH) {
                dg_show_search_results (dlg, root);
            }
            else {
                dg_release_t *r = dg_release_parse (root);
                if (r) {
                    dg_show_release (dlg, r);
                }
                else {
                    dg_set_status (dlg, "Discogs returned invalid release data.");
                }
            }
            if (root) {
                json_decref (root);
            }
        }
    }

    free (req->body);
    g_free (req->error);
    g_free (req->url);
    g_free (req->token);
    g_free (req);
    dg_dialog_unref (dlg);
    return FALSE;
}

// MARK: - Writing tags

typedef struct {
    dg_dialog_t *dlg;
    DB_playItem_t **items;
    int count;
    int failed;
} dg_write_job_t;

static void
dg_set_meta (DB_playItem_t *it, const char *key, const char *value) {
    if (value && *value) {
        deadbeef->pl_replace_meta (it, key, value);
    }
    else {
        deadbeef->pl_delete_meta (it, key);
    }
}

static void
dg_set_meta_multi (DB_playItem_t *it, const char *key, GPtrArray *values) {
    deadbeef->pl_delete_meta (it, key);
    for (guint i = 0; i < values->len; i++) {
        deadbeef->pl_append_meta (it, key, g_ptr_array_index (values, i));
    }
}

static void
dg_apply_metadata (DB_playItem_t *it, dg_release_t *r, dg_track_t *t) {
    char buf[64];

    dg_set_meta (it, "title", t->title);
    dg_set_meta (it, "artist", t->artist ? t->artist : r->artist);
    dg_set_meta (it, "album artist", r->artist);
    dg_set_meta (it, "album", r->title);

    snprintf (buf, sizeof (buf), "%d", t->track);
    dg_set_meta (it, "track", buf);
    snprintf (buf, sizeof (buf), "%d", r->disc_track_counts[t->disc - 1]);
    dg_set_meta (it, "numtracks", buf);
    if (r->num_discs > 1) {
        snprintf (buf, sizeof (buf), "%d", t->disc);
        dg_set_meta (it, "disc", buf);
        snprintf (buf, sizeof (buf), "%d", r->num_discs);
        dg_set_meta (it, "numdiscs", buf);
    }
    else {
        deadbeef->pl_delete_meta (it, "disc");
        deadbeef->pl_delete_meta (it, "numdiscs");
    }

    int full_date = deadbeef->conf_get_int ("discogs.full_date", 0);
    dg_set_meta (it, "year", full_date && *r->released ? r->released : r->year);

    int genre_mode = deadbeef->conf_get_int ("discogs.genre_mode", DG_GENRE_GENRES);
    GPtrArray *genres = g_ptr_array_new ();
    if (genre_mode != DG_GENRE_STYLES) {
        for (guint i = 0; i < r->genres->len; i++) {
            g_ptr_array_add (genres, g_ptr_array_index (r->genres, i));
        }
    }
    if (genre_mode != DG_GENRE_GENRES) {
        for (guint i = 0; i < r->styles->len; i++) {
            g_ptr_array_add (genres, g_ptr_array_index (r->styles, i));
        }
    }
    if (genres->len) {
        dg_set_meta_multi (it, "genre", genres);
    }
    g_ptr_array_unref (genres);

    if (deadbeef->conf_get_int ("discogs.write_extra", 1)) {
        dg_set_meta_multi (it, "LABEL", r->labels);
        dg_set_meta_multi (it, "CATALOGNUMBER", r->catnos);
        dg_set_meta (it, "COUNTRY", r->country);
        dg_set_meta (it, "MEDIA", r->media);
        snprintf (buf, sizeof (buf), "%" G_GINT64_FORMAT, r->id);
        dg_set_meta (it, "DISCOGS_RELEASE_ID", buf);
        if (r->master_id > 0) {
            snprintf (buf, sizeof (buf), "%" G_GINT64_FORMAT, r->master_id);
            dg_set_meta (it, "DISCOGS_MASTER_ID", buf);
        }
        else {
            deadbeef->pl_delete_meta (it, "DISCOGS_MASTER_ID");
        }
    }
}

static gboolean
dg_write_done (void *ctx) {
    dg_write_job_t *job = ctx;
    dg_dialog_t *dlg = job->dlg;

    if (job->count > 25) {
        deadbeef->sendmessage (DB_EV_PLAYLISTCHANGED, 0, DDB_PLAYLIST_CHANGE_CONTENT, 0);
    }
    else {
        for (int i = 0; i < job->count; i++) {
            ddb_event_track_t *ev = (ddb_event_track_t *)deadbeef->event_alloc (DB_EV_TRACKINFOCHANGED);
            ev->track = job->items[i];
            deadbeef->pl_item_ref (ev->track);
            deadbeef->event_send ((ddb_event_t *)ev, 0, 0);
        }
    }
    deadbeef->pl_save_all ();

    dlg->writing = 0;
    if (!dlg->closed) {
        char *status;
        if (job->failed) {
            status = g_strdup_printf ("Wrote tags to %d files. %d files could not be written (unsupported format or read-only).",
                                      job->count - job->failed, job->failed);
        }
        else {
            status = g_strdup_printf ("Wrote tags to %d files.", job->count);
        }
        dg_set_status (dlg, status);
        g_free (status);
        gtk_widget_set_sensitive (dlg->write_button, TRUE);
    }

    for (int i = 0; i < job->count; i++) {
        deadbeef->pl_item_unref (job->items[i]);
    }
    g_free (job->items);
    g_free (job);
    dg_dialog_unref (dlg);
    return FALSE;
}

static void
dg_write_worker (void *ctx) {
    dg_write_job_t *job = ctx;
    DB_decoder_t **decoders = deadbeef->plug_get_decoder_list ();

    for (int i = 0; i < job->count; i++) {
        DB_playItem_t *it = job->items[i];
        char decoder_id[100] = "";
        deadbeef->pl_lock ();
        const char *dec = deadbeef->pl_find_meta (it, ":DECODER");
        if (dec) {
            snprintf (decoder_id, sizeof (decoder_id), "%s", dec);
        }
        deadbeef->pl_unlock ();

        int written = 0;
        for (int d = 0; decoders[d]; d++) {
            if (!strcmp (decoders[d]->plugin.id, decoder_id)) {
                if (decoders[d]->write_metadata) {
                    written = decoders[d]->write_metadata (it) == 0;
                }
                break;
            }
        }
        if (!written) {
            job->failed++;
        }
    }

    g_idle_add (dg_write_done, job);
}

static void
on_write_clicked (GtkButton *button, gpointer user_data) {
    dg_dialog_t *dlg = user_data;
    dg_release_t *r = dlg->release;
    if (!r || dlg->writing) {
        return;
    }

    dg_write_job_t *job = g_new0 (dg_write_job_t, 1);
    job->dlg = dlg;
    job->items = g_new0 (DB_playItem_t *, dlg->num_slots);

    for (int i = 0; i < dlg->num_slots && i < r->num_tracks; i++) {
        DB_playItem_t *it = dlg->slots[i];
        if (!it) {
            continue;
        }
        dg_apply_metadata (it, r, &r->tracks[i]);
        deadbeef->pl_item_ref (it);
        job->items[job->count++] = it;
    }

    if (!job->count) {
        g_free (job->items);
        g_free (job);
        dg_set_status (dlg, "No files are assigned to release tracks.");
        return;
    }

    dlg->writing = 1;
    gtk_widget_set_sensitive (dlg->write_button, FALSE);
    dg_set_status (dlg, "Writing tags…");
    dg_dialog_ref (dlg);

    intptr_t tid = deadbeef->thread_start (dg_write_worker, job);
    if (!tid) {
        dg_write_done (job);
        return;
    }
    deadbeef->thread_detach (tid);
}

// MARK: - UI

static gboolean
dg_load_selected_release (void *user_data) {
    dg_dialog_t *dlg = user_data;
    dlg->load_timeout = 0;

    GtkTreeModel *model;
    GtkTreeIter iter;
    GtkTreeSelection *sel = gtk_tree_view_get_selection (GTK_TREE_VIEW (dlg->results_view));
    if (gtk_tree_selection_get_selected (sel, &model, &iter)) {
        gint64 id = 0;
        gtk_tree_model_get (model, &iter, RES_COL_ID, &id, -1);
        if (id > 0 && (!dlg->release || dlg->release->id != id)) {
            dg_load_release (dlg, id);
        }
    }
    return FALSE;
}

static void
on_results_selection_changed (GtkTreeSelection *selection, gpointer user_data) {
    dg_dialog_t *dlg = user_data;
    // Wait a bit, so moving through the list with the keyboard doesn't send a request per row.
    if (dlg->load_timeout) {
        g_source_remove (dlg->load_timeout);
    }
    dlg->load_timeout = g_timeout_add (400, dg_load_selected_release, dlg);
}

static void
on_search_clicked (GtkWidget *widget, gpointer user_data) {
    dg_search (user_data);
}

static void
dg_move_file (dg_dialog_t *dlg, int delta) {
    GtkTreeModel *model;
    GtkTreeIter iter;
    GtkTreeSelection *sel = gtk_tree_view_get_selection (GTK_TREE_VIEW (dlg->mapping_view));
    if (!gtk_tree_selection_get_selected (sel, &model, &iter)) {
        return;
    }
    GtkTreePath *path = gtk_tree_model_get_path (model, &iter);
    int row = gtk_tree_path_get_indices (path)[0];
    gtk_tree_path_free (path);

    int target = row + delta;
    if (target < 0 || target >= dlg->num_slots) {
        return;
    }
    DB_playItem_t *tmp = dlg->slots[row];
    dlg->slots[row] = dlg->slots[target];
    dlg->slots[target] = tmp;
    dg_refresh_mapping (dlg);

    path = gtk_tree_path_new_from_indices (target, -1);
    gtk_tree_selection_select_path (sel, path);
    gtk_tree_view_scroll_to_cell (GTK_TREE_VIEW (dlg->mapping_view), path, NULL, FALSE, 0, 0);
    gtk_tree_path_free (path);
}

static void
on_up_clicked (GtkButton *button, gpointer user_data) {
    dg_move_file (user_data, -1);
}

static void
on_down_clicked (GtkButton *button, gpointer user_data) {
    dg_move_file (user_data, 1);
}

static void
on_window_destroy (GtkWidget *widget, gpointer user_data) {
    dg_dialog_t *dlg = user_data;
    dlg->closed = 1;
    if (dlg->load_timeout) {
        g_source_remove (dlg->load_timeout);
        dlg->load_timeout = 0;
    }
    g_object_unref (dlg->results_store);
    g_object_unref (dlg->mapping_store);
    dg_dialog_unref (dlg);
}

static void
on_close_clicked (GtkButton *button, gpointer user_data) {
    dg_dialog_t *dlg = user_data;
    gtk_widget_destroy (dlg->window);
}

static void
dg_add_column (GtkWidget *view, const char *title, int col, gboolean expand) {
    GtkCellRenderer *renderer = gtk_cell_renderer_text_new ();
    if (expand) {
        g_object_set (renderer, "ellipsize", PANGO_ELLIPSIZE_END, NULL);
    }
    GtkTreeViewColumn *column = gtk_tree_view_column_new_with_attributes (title, renderer, "text", col, NULL);
    gtk_tree_view_column_set_resizable (column, TRUE);
    gtk_tree_view_column_set_expand (column, expand);
    if (expand) {
        gtk_tree_view_column_set_min_width (column, 150);
    }
    gtk_tree_view_append_column (GTK_TREE_VIEW (view), column);
}

static GtkWidget *
dg_scrolled (GtkWidget *child) {
    GtkWidget *scroll = gtk_scrolled_window_new (NULL, NULL);
    gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (scroll), GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_shadow_type (GTK_SCROLLED_WINDOW (scroll), GTK_SHADOW_IN);
    gtk_container_add (GTK_CONTAINER (scroll), child);
    return scroll;
}

static char *
dg_initial_query (DB_playItem_t *it, gint64 *release_id) {
    deadbeef->pl_lock ();
    const char *id = deadbeef->pl_find_meta (it, "DISCOGS_RELEASE_ID");
    *release_id = id ? g_ascii_strtoll (id, NULL, 10) : 0;

    const char *artist = deadbeef->pl_find_meta (it, "album artist");
    if (!artist) {
        artist = deadbeef->pl_find_meta (it, "albumartist");
    }
    if (!artist) {
        artist = deadbeef->pl_find_meta (it, "band");
    }
    if (!artist) {
        artist = deadbeef->pl_find_meta (it, "artist");
    }
    const char *album = deadbeef->pl_find_meta (it, "album");

    char *query;
    if (album) {
        query = g_strdup_printf ("%s %s", artist ? artist : "", album);
    }
    else {
        // No album tag: use the folder name, it's often "Artist - Album".
        const char *uri = deadbeef->pl_find_meta (it, ":URI");
        char *dir = g_path_get_dirname (uri ? uri : "");
        query = g_path_get_basename (dir);
        g_free (dir);
    }
    deadbeef->pl_unlock ();
    return g_strstrip (query);
}

static void
dg_dialog_show (DB_playItem_t **files, int num_files) {
    dg_dialog_t *dlg = g_new0 (dg_dialog_t, 1);
    dlg->refc = 1; // released by on_window_destroy
    dlg->files = files;
    dlg->num_files = num_files;

    GtkWidget *win = gtk_window_new (GTK_WINDOW_TOPLEVEL);
    dlg->window = win;
    gtk_window_set_title (GTK_WINDOW (win), "Tag with Discogs");
    gtk_window_set_default_size (GTK_WINDOW (win), 1000, 700);
    if (gtkui_plugin) {
        gtk_window_set_transient_for (GTK_WINDOW (win), GTK_WINDOW (gtkui_plugin->get_mainwin ()));
    }
    g_signal_connect (win, "destroy", G_CALLBACK (on_window_destroy), dlg);

    GtkWidget *vbox = gtk_box_new (GTK_ORIENTATION_VERTICAL, 8);
    gtk_container_set_border_width (GTK_CONTAINER (vbox), 12);
    gtk_container_add (GTK_CONTAINER (win), vbox);

    // Search row
    GtkWidget *hbox = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_box_pack_start (GTK_BOX (vbox), hbox, FALSE, FALSE, 0);
    dlg->search_entry = gtk_entry_new ();
    gtk_entry_set_placeholder_text (GTK_ENTRY (dlg->search_entry), "Artist and album, or a Discogs release URL or ID");
    gtk_box_pack_start (GTK_BOX (hbox), dlg->search_entry, TRUE, TRUE, 0);
    g_signal_connect (dlg->search_entry, "activate", G_CALLBACK (on_search_clicked), dlg);
    dlg->search_button = gtk_button_new_with_mnemonic ("_Search");
    gtk_box_pack_start (GTK_BOX (hbox), dlg->search_button, FALSE, FALSE, 0);
    g_signal_connect (dlg->search_button, "clicked", G_CALLBACK (on_search_clicked), dlg);

    GtkWidget *paned = gtk_paned_new (GTK_ORIENTATION_VERTICAL);
    gtk_box_pack_start (GTK_BOX (vbox), paned, TRUE, TRUE, 0);

    // Search results
    dlg->results_store = gtk_list_store_new (RES_NUM_COLS, G_TYPE_INT64, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING,
                                             G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING);
    dlg->results_view = gtk_tree_view_new_with_model (GTK_TREE_MODEL (dlg->results_store));
    dg_add_column (dlg->results_view, "Release", RES_COL_TITLE, TRUE);
    dg_add_column (dlg->results_view, "Year", RES_COL_YEAR, FALSE);
    dg_add_column (dlg->results_view, "Country", RES_COL_COUNTRY, FALSE);
    dg_add_column (dlg->results_view, "Format", RES_COL_FORMAT, TRUE);
    dg_add_column (dlg->results_view, "Label", RES_COL_LABEL, FALSE);
    dg_add_column (dlg->results_view, "Cat#", RES_COL_CATNO, FALSE);
    g_signal_connect (gtk_tree_view_get_selection (GTK_TREE_VIEW (dlg->results_view)), "changed",
                      G_CALLBACK (on_results_selection_changed), dlg);
    GtkWidget *results_scroll = dg_scrolled (dlg->results_view);
    gtk_widget_set_size_request (results_scroll, -1, 150);
    gtk_paned_pack1 (GTK_PANED (paned), results_scroll, TRUE, FALSE);

    // Release info + mapping
    GtkWidget *lower = gtk_box_new (GTK_ORIENTATION_VERTICAL, 8);
    gtk_paned_pack2 (GTK_PANED (paned), lower, TRUE, FALSE);

    dlg->release_label = gtk_label_new ("Select a release to see its tracklist.");
    gtk_label_set_xalign (GTK_LABEL (dlg->release_label), 0);
    gtk_label_set_line_wrap (GTK_LABEL (dlg->release_label), TRUE);
    gtk_label_set_selectable (GTK_LABEL (dlg->release_label), TRUE);
    gtk_widget_set_margin_top (dlg->release_label, 8);
    gtk_box_pack_start (GTK_BOX (lower), dlg->release_label, FALSE, FALSE, 0);

    GtkWidget *map_hbox = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_box_pack_start (GTK_BOX (lower), map_hbox, TRUE, TRUE, 0);

    dlg->mapping_store = gtk_list_store_new (MAP_NUM_COLS, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING,
                                             G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING);
    dlg->mapping_view = gtk_tree_view_new_with_model (GTK_TREE_MODEL (dlg->mapping_store));
    dg_add_column (dlg->mapping_view, "Pos", MAP_COL_POSITION, FALSE);
    dg_add_column (dlg->mapping_view, "#", MAP_COL_NUMBER, FALSE);
    dg_add_column (dlg->mapping_view, "Title", MAP_COL_TITLE, TRUE);
    dg_add_column (dlg->mapping_view, "Artist", MAP_COL_ARTIST, TRUE);
    dg_add_column (dlg->mapping_view, "Length", MAP_COL_DURATION, FALSE);
    dg_add_column (dlg->mapping_view, "File", MAP_COL_FILE, TRUE);
    dg_add_column (dlg->mapping_view, "File Length", MAP_COL_FILE_DURATION, FALSE);
    gtk_box_pack_start (GTK_BOX (map_hbox), dg_scrolled (dlg->mapping_view), TRUE, TRUE, 0);

    GtkWidget *move_box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 4);
    gtk_box_pack_start (GTK_BOX (map_hbox), move_box, FALSE, FALSE, 0);
    dlg->up_button = gtk_button_new_with_mnemonic ("File _Up");
    gtk_widget_set_tooltip_text (dlg->up_button, "Move the selected file to the previous Discogs track");
    g_signal_connect (dlg->up_button, "clicked", G_CALLBACK (on_up_clicked), dlg);
    gtk_box_pack_start (GTK_BOX (move_box), dlg->up_button, FALSE, FALSE, 0);
    dlg->down_button = gtk_button_new_with_mnemonic ("File _Down");
    gtk_widget_set_tooltip_text (dlg->down_button, "Move the selected file to the next Discogs track");
    g_signal_connect (dlg->down_button, "clicked", G_CALLBACK (on_down_clicked), dlg);
    gtk_box_pack_start (GTK_BOX (move_box), dlg->down_button, FALSE, FALSE, 0);

    // Status + buttons
    GtkWidget *bottom = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_box_pack_start (GTK_BOX (vbox), bottom, FALSE, FALSE, 0);
    dlg->status_label = gtk_label_new ("");
    gtk_label_set_xalign (GTK_LABEL (dlg->status_label), 0);
    gtk_label_set_line_wrap (GTK_LABEL (dlg->status_label), TRUE);
    gtk_box_pack_start (GTK_BOX (bottom), dlg->status_label, TRUE, TRUE, 0);
    GtkWidget *close_button = gtk_button_new_with_mnemonic ("_Close");
    g_signal_connect (close_button, "clicked", G_CALLBACK (on_close_clicked), dlg);
    gtk_box_pack_end (GTK_BOX (bottom), close_button, FALSE, FALSE, 0);
    dlg->write_button = gtk_button_new_with_mnemonic ("_Write Tags");
    gtk_widget_set_sensitive (dlg->write_button, FALSE);
    g_signal_connect (dlg->write_button, "clicked", G_CALLBACK (on_write_clicked), dlg);
    gtk_box_pack_end (GTK_BOX (bottom), dlg->write_button, FALSE, FALSE, 0);

    gint64 release_id = 0;
    char *query = dg_initial_query (files[0], &release_id);
    gtk_entry_set_text (GTK_ENTRY (dlg->search_entry), query);
    g_free (query);

    gtk_widget_show_all (win);

    if (release_id > 0) {
        char *id = g_strdup_printf ("r%" G_GINT64_FORMAT, release_id);
        gtk_entry_set_text (GTK_ENTRY (dlg->search_entry), id);
        g_free (id);
        dg_load_release (dlg, release_id);
    }
    else {
        dg_search (dlg);
    }
}

// MARK: - Plugin

typedef struct {
    DB_playItem_t **files;
    int count;
    int skipped;
} dg_open_request_t;

static gboolean
dg_open_dialog_cb (void *ctx) {
    dg_open_request_t *req = ctx;
    if (req->count > 0) {
        dg_dialog_show (req->files, req->count);
    }
    else {
        g_free (req->files);
        GtkWidget *msg = gtk_message_dialog_new (gtkui_plugin ? GTK_WINDOW (gtkui_plugin->get_mainwin ()) : NULL,
                                                 GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT, GTK_MESSAGE_INFO,
                                                 GTK_BUTTONS_OK, "No taggable files selected");
        gtk_message_dialog_format_secondary_text (GTK_MESSAGE_DIALOG (msg),
                                                  "Discogs Tagger can only tag local files, not streams or CUE sheet tracks.");
        gtk_dialog_run (GTK_DIALOG (msg));
        gtk_widget_destroy (msg);
    }
    g_free (req);
    return FALSE;
}

static int
dg_action_callback (DB_plugin_action_t *action, ddb_action_context_t ctx) {
    if (ctx != DDB_ACTION_CTX_SELECTION && ctx != DDB_ACTION_CTX_PLAYLIST) {
        return 0;
    }
    ddb_playlist_t *plt = deadbeef->action_get_playlist ();
    if (!plt) {
        return 0;
    }

    dg_open_request_t *req = g_new0 (dg_open_request_t, 1);
    deadbeef->pl_lock ();
    int total = deadbeef->plt_get_item_count (plt, PL_MAIN);
    req->files = g_new0 (DB_playItem_t *, MAX (total, 1));
    DB_playItem_t *it = deadbeef->plt_get_first (plt, PL_MAIN);
    while (it) {
        if (ctx == DDB_ACTION_CTX_PLAYLIST || deadbeef->pl_is_selected (it)) {
            const char *uri = deadbeef->pl_find_meta (it, ":URI");
            int is_subtrack = deadbeef->pl_get_item_flags (it) & DDB_IS_SUBTRACK;
            if (uri && deadbeef->is_local_file (uri) && !is_subtrack && req->count < total) {
                deadbeef->pl_item_ref (it);
                req->files[req->count++] = it;
            }
            else {
                req->skipped++;
            }
        }
        DB_playItem_t *next = deadbeef->pl_get_next (it, PL_MAIN);
        deadbeef->pl_item_unref (it);
        it = next;
    }
    deadbeef->pl_unlock ();
    deadbeef->plt_unref (plt);

    // Action callbacks may be called from other threads (e.g. hotkeys), so open the dialog on the GTK main thread.
    g_idle_add (dg_open_dialog_cb, req);
    return 0;
}

static DB_plugin_action_t dg_action = {
    .title = "Tag with Discogs…",
    .name = "discogs_tag",
    .flags = DB_ACTION_SINGLE_TRACK | DB_ACTION_MULTIPLE_TRACKS | DB_ACTION_ADD_MENU,
    .callback2 = dg_action_callback,
    .next = NULL,
};

static DB_plugin_action_t *
dg_get_actions (DB_playItem_t *it) {
    return &dg_action;
}

static int
dg_start (void) {
    curl_global_init (CURL_GLOBAL_DEFAULT);
    return 0;
}

static int
dg_stop (void) {
    return 0;
}

static int
dg_connect (void) {
    gtkui_plugin = (ddb_gtkui_t *)deadbeef->plug_get_for_id (DDB_GTKUI_PLUGIN_ID);
    if (!gtkui_plugin) {
        fprintf (stderr, "discogs: GTK3 UI plugin not found\n");
        return -1;
    }
    return 0;
}

static const char dg_settings_dlg[] =
    "property \"Discogs personal access token\" entry discogs.token \"\";\n"
    "property \"Genre tag\" select[3] discogs.genre_mode 0 Genres Styles \"Genres and styles\";\n"
    "property \"Write the full release date (YYYY-MM-DD) instead of the year\" checkbox discogs.full_date 0;\n"
    "property \"Use artist names as credited on the release (ANV)\" checkbox discogs.use_anv 0;\n"
    "property \"Write label, catalog number, country, media and Discogs IDs\" checkbox discogs.write_extra 1;\n";

static DB_misc_t plugin = {
    .plugin.api_vmajor = 1,
    .plugin.api_vminor = DDB_API_LEVEL,
    .plugin.version_major = 1,
    .plugin.version_minor = 0,
    .plugin.type = DB_PLUGIN_MISC,
    .plugin.id = "discogs_tagger",
    .plugin.name = "Discogs Tagger",
    .plugin.descr = "Tag files with release data from Discogs.\n\n"
                    "Select the tracks of an album, right-click them and choose \"Tag with Discogs…\".\n\n"
                    "Needs a Discogs personal access token, which you can create at "
                    "https://www.discogs.com/settings/developers\n\n"
                    "This plugin uses the Discogs API but is not affiliated with, sponsored or endorsed by Discogs.",
    .plugin.copyright = "Discogs Tagger plugin for DeaDBeeF\n"
                        "Copyright (C) 2026 pavethem\n"
                        "\n"
                        "This software is provided 'as-is', without any express or implied\n"
                        "warranty.  In no event will the authors be held liable for any damages\n"
                        "arising from the use of this software.\n"
                        "\n"
                        "Permission is granted to anyone to use this software for any purpose,\n"
                        "including commercial applications, and to alter it and redistribute it\n"
                        "freely, subject to the following restrictions:\n"
                        "\n"
                        "1. The origin of this software must not be misrepresented; you must not\n"
                        " claim that you wrote the original software. If you use this software\n"
                        " in a product, an acknowledgment in the product documentation would be\n"
                        " appreciated but is not required.\n"
                        "\n"
                        "2. Altered source versions must be plainly marked as such, and must not be\n"
                        " misrepresented as being the original software.\n"
                        "\n"
                        "3. This notice may not be removed or altered from any source distribution.\n",
    .plugin.website = "https://www.discogs.com/developers",
    .plugin.start = dg_start,
    .plugin.stop = dg_stop,
    .plugin.connect = dg_connect,
    .plugin.get_actions = dg_get_actions,
    .plugin.configdialog = dg_settings_dlg,
};

DB_plugin_t *
ddb_discogs_load (DB_functions_t *api) {
    deadbeef = api;
    return DB_PLUGIN (&plugin);
}
