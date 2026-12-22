/*
 * karaoke_lyrics - Descargador de letras con tiempos para karaoke
 * Usa la API pública de LRCLIB (https://lrclib.net)
 *
 * Compilar: make
 * Dependencias: gtk+-3.0, json-glib-1.0, libcurl
 */

#include <gtk/gtk.h>
#include <curl/curl.h>
#include <json-glib/json-glib.h>
#include <string.h>
#include <stdlib.h>
#include <ctype.h>

typedef struct {
    char *artist;
    char *track;
    char *album;
    double duration;
    char *plain_lyrics;
    char *synced_lyrics; /* formato LRC */
    gboolean has_synced;
} SongResult;

typedef struct {
    gint64 time_ms;   /* milisegundos desde inicio */
    char *text;
    GtkTextIter start_iter;
    GtkTextIter end_iter;
    gboolean iters_set;
} LyricLine;

typedef struct {
    GtkWidget *window;
    GtkWidget *artist_entry;
    GtkWidget *track_entry;
    GtkWidget *search_button;
    GtkWidget *about_button;
    GtkWidget *results_view;
    GtkWidget *lyrics_view;
    GtkWidget *status_label;
    GtkWidget *save_lrc_button;
    GtkWidget *save_txt_button;
    GtkWidget *play_button;
    GtkWidget *stop_button;
    GtkWidget *time_label;

    GtkListStore *results_store;
    GPtrArray *results;      /* SongResult* */
    GPtrArray *lyric_lines;  /* LyricLine* */
    gint current_line;

    guint play_timeout_id;
    gint64 play_start_us;    /* g_get_monotonic_time() al iniciar */
    gboolean playing;

    /* búsqueda en curso */
    gboolean searching;
} App;

enum {
    COL_TRACK = 0,
    COL_ARTIST,
    COL_ALBUM,
    COL_DURATION,
    COL_SYNCED,
    COL_INDEX,
    N_COLS
};

static void set_status(App *app, const char *msg) {
    gtk_label_set_text(GTK_LABEL(app->status_label), msg);
}

static void free_lyric_line(gpointer p) {
    LyricLine *l = (LyricLine *)p;
    if (!l) return;
    g_free(l->text);
    g_free(l);
}

static void clear_lyric_lines(App *app) {
    if (app->lyric_lines) {
        g_ptr_array_set_size(app->lyric_lines, 0);
    }
    app->current_line = -1;
}

static void free_song_result(gpointer p) {
    SongResult *s = (SongResult *)p;
    if (!s) return;
    g_free(s->artist);
    g_free(s->track);
    g_free(s->album);
    g_free(s->plain_lyrics);
    g_free(s->synced_lyrics);
    g_free(s);
}

static void clear_results(App *app) {
    gtk_list_store_clear(app->results_store);
    if (app->results) {
        g_ptr_array_set_size(app->results, 0);
    }
}

/* ---------- Utilidades de red ---------- */

typedef struct {
    char *data;
    size_t size;
} MemBuf;

static size_t write_cb(void *contents, size_t size, size_t nmemb, void *userp) {
    size_t realsize = size * nmemb;
    MemBuf *mem = (MemBuf *)userp;
    char *ptr = realloc(mem->data, mem->size + realsize + 1);
    if (!ptr) return 0;
    mem->data = ptr;
    memcpy(&(mem->data[mem->size]), contents, realsize);
    mem->size += realsize;
    mem->data[mem->size] = '\0';
    return realsize;
}

static char *url_encode(CURL *curl, const char *s) {
    if (!s) return g_strdup("");
    char *enc = curl_easy_escape(curl, s, 0);
    if (!enc) return g_strdup("");
    char *out = g_strdup(enc);
    curl_free(enc);
    return out;
}

/* ---------- Parseo LRC ---------- */

static gint64 parse_lrc_timestamp(const char *ts) {
    /* formatos: mm:ss.xx o mm:ss.xxx */
    int mm = 0, ss = 0, cs = 0;
    int n = 0;
    if (sscanf(ts, "%d:%d.%n", &mm, &ss, &n) < 2) return -1;
    const char *frac = ts + n;
    int frac_len = 0;
    int frac_val = 0;
    while (frac[frac_len] && isdigit((unsigned char)frac[frac_len])) {
        frac_val = frac_val * 10 + (frac[frac_len] - '0');
        frac_len++;
    }
    if (frac_len == 1) cs = frac_val * 100;
    else if (frac_len == 2) cs = frac_val * 10;
    else if (frac_len >= 3) {
        while (frac_len > 3) { frac_val /= 10; frac_len--; }
        cs = frac_val;
    } else {
        cs = 0;
    }
    return (gint64)mm * 60 * 1000 + (gint64)ss * 1000 + (gint64)cs;
}

static void parse_synced_lyrics(App *app, const char *synced) {
    clear_lyric_lines(app);
    if (!synced || !*synced) return;

    char **lines = g_strsplit(synced, "\n", -1);
    for (int i = 0; lines[i]; i++) {
        char *line = g_strstrip(lines[i]);
        if (!*line) continue;
        const char *p = line;
        GArray *times = g_array_new(FALSE, FALSE, sizeof(gint64));
        while (*p == '[') {
            const char *end = strchr(p, ']');
            if (!end) break;
            char ts[64];
            size_t len = (size_t)(end - p - 1);
            if (len >= sizeof(ts)) len = sizeof(ts) - 1;
            memcpy(ts, p + 1, len);
            ts[len] = '\0';
            gint64 ms = parse_lrc_timestamp(ts);
            if (ms >= 0) g_array_append_val(times, ms);
            p = end + 1;
        }
        const char *text = p;
        while (*text == ' ') text++;
        for (guint t = 0; t < times->len; t++) {
            LyricLine *ll = g_new0(LyricLine, 1);
            ll->time_ms = g_array_index(times, gint64, t);
            ll->text = g_strdup(text);
            ll->iters_set = FALSE;
            g_ptr_array_add(app->lyric_lines, ll);
        }
        g_array_free(times, TRUE);
    }
    g_strfreev(lines);

    for (guint i = 1; i < app->lyric_lines->len; i++) {
        LyricLine *key = g_ptr_array_index(app->lyric_lines, i);
        gint j = (gint)i - 1;
        while (j >= 0) {
            LyricLine *lj = g_ptr_array_index(app->lyric_lines, j);
            if (lj->time_ms <= key->time_ms) break;
            g_ptr_array_index(app->lyric_lines, j + 1) = lj;
            j--;
        }
        g_ptr_array_index(app->lyric_lines, j + 1) = key;
    }
}

/* ---------- Mostrar letras ---------- */

static void apply_lyric_tags(GtkTextBuffer *buf) {
    GtkTextTagTable *table = gtk_text_buffer_get_tag_table(buf);
    if (!gtk_text_tag_table_lookup(table, "active")) {
        gtk_text_buffer_create_tag(buf, "active",
            "weight", PANGO_WEIGHT_BOLD,
            "scale", 1.3,
            "foreground", "#1a73e8",
            NULL);
    }
    if (!gtk_text_tag_table_lookup(table, "past")) {
        gtk_text_buffer_create_tag(buf, "past",
            "foreground", "#888888",
            NULL);
    }
    if (!gtk_text_tag_table_lookup(table, "future")) {
        gtk_text_buffer_create_tag(buf, "future",
            "foreground", "#222222",
            NULL);
    }
    if (!gtk_text_tag_table_lookup(table, "time")) {
        gtk_text_buffer_create_tag(buf, "time",
            "foreground", "#888888",
            "family", "monospace",
            "scale", 0.9,
            NULL);
    }
}

static void format_time(gint64 ms, char *out, size_t outsz) {
    if (ms < 0) ms = 0;
    gint64 total_sec = ms / 1000;
    gint64 mm = total_sec / 60;
    gint64 ss = total_sec % 60;
    gint64 cs = (ms % 1000) / 10;
    g_snprintf(out, outsz, "%02" G_GINT64_FORMAT ":%02" G_GINT64_FORMAT ".%02" G_GINT64_FORMAT, mm, ss, cs);
}

static void display_lyrics(App *app, SongResult *song) {
    GtkTextBuffer *buf = gtk_text_view_get_buffer(GTK_TEXT_VIEW(app->lyrics_view));
    gtk_text_buffer_set_text(buf, "", 0);
    apply_lyric_tags(buf);
    clear_lyric_lines(app);

    if (!song) return;

    if (song->synced_lyrics && *song->synced_lyrics) {
        parse_synced_lyrics(app, song->synced_lyrics);
        GtkTextIter iter;
        gtk_text_buffer_get_end_iter(buf, &iter);
        for (guint i = 0; i < app->lyric_lines->len; i++) {
            LyricLine *ll = g_ptr_array_index(app->lyric_lines, i);
            char tbuf[32];
            format_time(ll->time_ms, tbuf, sizeof(tbuf));
            char prefix[48];
            g_snprintf(prefix, sizeof(prefix), "[%s] ", tbuf);
            gtk_text_buffer_insert_with_tags_by_name(buf, &iter, prefix, -1, "time", NULL);

            gtk_text_buffer_get_end_iter(buf, &iter);
            ll->start_iter = iter;
            gtk_text_buffer_insert_with_tags_by_name(buf, &iter,
                ll->text && *ll->text ? ll->text : "♪", -1, "future", NULL);
            gtk_text_buffer_get_end_iter(buf, &iter);
            ll->end_iter = iter;
            ll->iters_set = TRUE;
            gtk_text_buffer_insert(buf, &iter, "\n", -1);
        }
        if (app->lyric_lines->len == 0) {
            gtk_text_buffer_get_end_iter(buf, &iter);
            gtk_text_buffer_insert(buf, &iter, "(Letra sincronizada vacía)\n", -1);
        }
    } else if (song->plain_lyrics && *song->plain_lyrics) {
        gtk_text_buffer_set_text(buf, song->plain_lyrics, -1);
        GtkTextIter start, end;
        gtk_text_buffer_get_bounds(buf, &start, &end);
        gtk_text_buffer_apply_tag_by_name(buf, "future", &start, &end);
    } else {
        gtk_text_buffer_set_text(buf, "(Sin letra disponible)", -1);
    }

    GtkTextIter start;
    gtk_text_buffer_get_start_iter(buf, &start);
    gtk_text_buffer_place_cursor(buf, &start);
    GtkTextMark *mark = gtk_text_buffer_get_insert(buf);
    gtk_text_view_scroll_mark_onscreen(GTK_TEXT_VIEW(app->lyrics_view), mark);
}

/* ---------- Reproducción / resaltado ---------- */

static void clear_highlights(App *app) {
    GtkTextBuffer *buf = gtk_text_view_get_buffer(GTK_TEXT_VIEW(app->lyrics_view));
    GtkTextIter start, end;
    gtk_text_buffer_get_bounds(buf, &start, &end);
    gtk_text_buffer_remove_tag_by_name(buf, "active", &start, &end);
    gtk_text_buffer_remove_tag_by_name(buf, "past", &start, &end);
    gtk_text_buffer_remove_tag_by_name(buf, "future", &start, &end);
    gtk_text_buffer_apply_tag_by_name(buf, "future", &start, &end);
}

static void highlight_line(App *app, gint index) {
    if (!app->lyric_lines || app->lyric_lines->len == 0) return;
    GtkTextBuffer *buf = gtk_text_view_get_buffer(GTK_TEXT_VIEW(app->lyrics_view));

    for (guint i = 0; i < app->lyric_lines->len; i++) {
        LyricLine *ll = g_ptr_array_index(app->lyric_lines, i);
        if (!ll->iters_set) continue;
        gtk_text_buffer_remove_tag_by_name(buf, "active", &ll->start_iter, &ll->end_iter);
        gtk_text_buffer_remove_tag_by_name(buf, "past", &ll->start_iter, &ll->end_iter);
        gtk_text_buffer_remove_tag_by_name(buf, "future", &ll->start_iter, &ll->end_iter);
        if ((gint)i < index) {
            gtk_text_buffer_apply_tag_by_name(buf, "past", &ll->start_iter, &ll->end_iter);
        } else if ((gint)i == index) {
            gtk_text_buffer_apply_tag_by_name(buf, "active", &ll->start_iter, &ll->end_iter);
        } else {
            gtk_text_buffer_apply_tag_by_name(buf, "future", &ll->start_iter, &ll->end_iter);
        }
    }

    if (index >= 0 && (guint)index < app->lyric_lines->len) {
        LyricLine *ll = g_ptr_array_index(app->lyric_lines, index);
        if (ll->iters_set) {
            GtkTextMark *mark = gtk_text_buffer_create_mark(buf, NULL, &ll->start_iter, FALSE);
            gtk_text_view_scroll_to_mark(GTK_TEXT_VIEW(app->lyrics_view), mark, 0.1, TRUE, 0.0, 0.3);
            gtk_text_buffer_delete_mark(buf, mark);
        }
    }
}

static gboolean playback_tick(gpointer data) {
    App *app = (App *)data;
    if (!app->playing) return G_SOURCE_REMOVE;
    if (!app->lyric_lines || app->lyric_lines->len == 0) {
        app->playing = FALSE;
        return G_SOURCE_REMOVE;
    }

    gint64 now_us = g_get_monotonic_time();
    gint64 elapsed_ms = (now_us - app->play_start_us) / 1000;

    char tbuf[32];
    format_time(elapsed_ms, tbuf, sizeof(tbuf));
    char label[64];
    g_snprintf(label, sizeof(label), "Tiempo: %s", tbuf);
    gtk_label_set_text(GTK_LABEL(app->time_label), label);

    gint idx = -1;
    for (guint i = 0; i < app->lyric_lines->len; i++) {
        LyricLine *ll = g_ptr_array_index(app->lyric_lines, i);
        if (ll->time_ms <= elapsed_ms) idx = (gint)i;
        else break;
    }

    if (idx != app->current_line) {
        app->current_line = idx;
        highlight_line(app, idx);
    }

    LyricLine *last = g_ptr_array_index(app->lyric_lines, app->lyric_lines->len - 1);
    if (elapsed_ms > last->time_ms + 15000) {
        app->playing = FALSE;
        gtk_button_set_label(GTK_BUTTON(app->play_button), "▶ Vista previa");
        set_status(app, "Vista previa finalizada.");
        return G_SOURCE_REMOVE;
    }

    return G_SOURCE_CONTINUE;
}

static void stop_playback(App *app) {
    if (app->play_timeout_id) {
        g_source_remove(app->play_timeout_id);
        app->play_timeout_id = 0;
    }
    app->playing = FALSE;
    gtk_button_set_label(GTK_BUTTON(app->play_button), "▶ Vista previa");
}

static void on_play_clicked(GtkButton *btn, gpointer data) {
    (void)btn;
    App *app = (App *)data;
    if (!app->lyric_lines || app->lyric_lines->len == 0) {
        set_status(app, "No hay letra sincronizada para previsualizar.");
        return;
    }
    if (app->playing) {
        stop_playback(app);
        set_status(app, "Vista previa en pausa.");
        return;
    }
    app->playing = TRUE;
    app->play_start_us = g_get_monotonic_time();
    if (app->current_line >= 0 && (guint)app->current_line < app->lyric_lines->len) {
        LyricLine *ll = g_ptr_array_index(app->lyric_lines, app->current_line);
        app->play_start_us = g_get_monotonic_time() - (ll->time_ms * 1000);
    } else {
        app->current_line = -1;
    }
    gtk_button_set_label(GTK_BUTTON(app->play_button), "⏸ Pausar");
    set_status(app, "Reproduciendo vista previa de tiempos...");
    app->play_timeout_id = g_timeout_add(100, playback_tick, app);
}

static void on_stop_clicked(GtkButton *btn, gpointer data) {
    (void)btn;
    App *app = (App *)data;
    stop_playback(app);
    app->current_line = -1;
    gtk_label_set_text(GTK_LABEL(app->time_label), "Tiempo: 00:00.00");
    clear_highlights(app);
    set_status(app, "Vista previa detenida.");
}

/* ---------- Búsqueda (hilo) ---------- */

typedef struct {
    App *app;
    char *artist;
    char *track;
    char *error;
    GPtrArray *results; /* SongResult* */
} SearchTask;

static gboolean search_done_idle(gpointer data) {
    SearchTask *task = (SearchTask *)data;
    App *app = task->app;
    app->searching = FALSE;
    gtk_widget_set_sensitive(app->search_button, TRUE);
    gtk_button_set_label(GTK_BUTTON(app->search_button), "Buscar");

    clear_results(app);

    if (task->error) {
        set_status(app, task->error);
    } else if (!task->results || task->results->len == 0) {
        set_status(app, "No se encontraron resultados. Prueba con otros términos.");
    } else {
        for (guint i = 0; i < task->results->len; i++) {
            SongResult *s = g_ptr_array_index(task->results, i);
            g_ptr_array_add(app->results, s);

            char dur[32];
            if (s->duration > 0) {
                int mm = (int)(s->duration) / 60;
                int ss = (int)(s->duration) % 60;
                g_snprintf(dur, sizeof(dur), "%d:%02d", mm, ss);
            } else {
                g_strlcpy(dur, "-", sizeof(dur));
            }

            GtkTreeIter iter;
            gtk_list_store_append(app->results_store, &iter);
            gtk_list_store_set(app->results_store, &iter,
                COL_TRACK, s->track ? s->track : "",
                COL_ARTIST, s->artist ? s->artist : "",
                COL_ALBUM, s->album ? s->album : "",
                COL_DURATION, dur,
                COL_SYNCED, s->has_synced ? "Sí" : "No",
                COL_INDEX, (gint)i,
                -1);
        }
        g_ptr_array_set_free_func(task->results, NULL);
        g_ptr_array_set_size(task->results, 0);

        char msg[128];
        g_snprintf(msg, sizeof(msg), "Se encontraron %u resultado(s). Selecciona uno para ver la letra.", app->results->len);
        set_status(app, msg);

        GtkTreeIter first;
        if (gtk_tree_model_get_iter_first(GTK_TREE_MODEL(app->results_store), &first)) {
            GtkTreeSelection *sel = gtk_tree_view_get_selection(GTK_TREE_VIEW(app->results_view));
            gtk_tree_selection_select_iter(sel, &first);
        }
    }

    g_free(task->artist);
    g_free(task->track);
    g_free(task->error);
    if (task->results) g_ptr_array_unref(task->results);
    g_free(task);
    return G_SOURCE_REMOVE;
}

static gpointer search_thread(gpointer data) {
    SearchTask *task = (SearchTask *)data;

    CURL *curl = curl_easy_init();
    if (!curl) {
        task->error = g_strdup("No se pudo inicializar CURL.");
        g_idle_add(search_done_idle, task);
        return NULL;
    }

    char *ea = url_encode(curl, task->artist);
    char *et = url_encode(curl, task->track);

    GString *url = g_string_new("https://lrclib.net/api/search?");
    gboolean first = TRUE;
    if (task->artist && *task->artist) {
        g_string_append_printf(url, "artist_name=%s", ea);
        first = FALSE;
    }
    if (task->track && *task->track) {
        g_string_append_printf(url, "%strack_name=%s", first ? "" : "&", et);
        first = FALSE;
    }
    if (first) {
        g_string_append(url, "q=");
    }

    g_free(ea);
    g_free(et);

    MemBuf mem = {0};
    mem.data = malloc(1);
    mem.size = 0;
    mem.data[0] = '\0';

    struct curl_slist *headers = NULL;
    headers = curl_slist_append(headers, "User-Agent: karaoke-lyrics-gtk/1.56 (https://lrclib.net)");

    curl_easy_setopt(curl, CURLOPT_URL, url->str);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, (void *)&mem);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");

    CURLcode res = curl_easy_perform(curl);

    if (res != CURLE_OK) {
        task->error = g_strdup_printf("Error de red: %s", curl_easy_strerror(res));
    } else {
        long http_code = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
        if (http_code != 200) {
            task->error = g_strdup_printf("Error del servidor (HTTP %ld)", http_code);
        } else {
            GError *jerr = NULL;
            JsonParser *parser = json_parser_new();
            if (!json_parser_load_from_data(parser, mem.data, (gssize)mem.size, &jerr)) {
                task->error = g_strdup_printf("Error al leer respuesta: %s", jerr ? jerr->message : "desconocido");
                if (jerr) g_error_free(jerr);
                g_object_unref(parser);
            } else {
                JsonNode *root = json_parser_get_root(parser);
                if (!JSON_NODE_HOLDS_ARRAY(root)) {
                    task->error = g_strdup("Respuesta inesperada de la API.");
                } else {
                    JsonArray *arr = json_node_get_array(root);
                    guint n = json_array_get_length(arr);
                    task->results = g_ptr_array_new_with_free_func(free_song_result);
                    for (guint i = 0; i < n; i++) {
                        JsonObject *obj = json_array_get_object_element(arr, i);
                        if (!obj) continue;
                        SongResult *sr = g_new0(SongResult, 1);
                        const char *tn = json_object_has_member(obj, "trackName") && !json_object_get_null_member(obj, "trackName")
                            ? json_object_get_string_member(obj, "trackName") : NULL;
                        const char *an = json_object_has_member(obj, "artistName") && !json_object_get_null_member(obj, "artistName")
                            ? json_object_get_string_member(obj, "artistName") : NULL;
                        const char *al = json_object_has_member(obj, "albumName") && !json_object_get_null_member(obj, "albumName")
                            ? json_object_get_string_member(obj, "albumName") : NULL;
                        const char *pl = json_object_has_member(obj, "plainLyrics") && !json_object_get_null_member(obj, "plainLyrics")
                            ? json_object_get_string_member(obj, "plainLyrics") : NULL;
                        const char *sl = json_object_has_member(obj, "syncedLyrics") && !json_object_get_null_member(obj, "syncedLyrics")
                            ? json_object_get_string_member(obj, "syncedLyrics") : NULL;

                        sr->track = g_strdup(tn ? tn : "");
                        sr->artist = g_strdup(an ? an : "");
                        sr->album = g_strdup(al ? al : "");
                        sr->plain_lyrics = g_strdup(pl ? pl : "");
                        sr->synced_lyrics = g_strdup(sl ? sl : "");
                        sr->has_synced = (sl && *sl);
                        if (json_object_has_member(obj, "duration") && !json_object_get_null_member(obj, "duration")) {
                            sr->duration = json_object_get_double_member(obj, "duration");
                        }
                        g_ptr_array_add(task->results, sr);
                    }
                }
                g_object_unref(parser);
            }
        }
    }

    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    free(mem.data);
    g_string_free(url, TRUE);

    g_idle_add(search_done_idle, task);
    return NULL;
}

static void on_search_clicked(GtkButton *btn, gpointer data) {
    (void)btn;
    App *app = (App *)data;
    if (app->searching) return;

    const char *artist = gtk_entry_get_text(GTK_ENTRY(app->artist_entry));
    const char *track = gtk_entry_get_text(GTK_ENTRY(app->track_entry));

    if ((!artist || !*artist) && (!track || !*track)) {
        set_status(app, "Escribe al menos el artista o el nombre de la canción.");
        return;
    }

    stop_playback(app);
    app->searching = TRUE;
    gtk_widget_set_sensitive(app->search_button, FALSE);
    gtk_button_set_label(GTK_BUTTON(app->search_button), "Buscando...");
    set_status(app, "Buscando letras en LRCLIB...");

    SearchTask *task = g_new0(SearchTask, 1);
    task->app = app;
    task->artist = g_strdup(artist ? artist : "");
    task->track = g_strdup(track ? track : "");

    g_thread_new("search-thread", search_thread, task);
}

static void on_entry_activate(GtkEntry *entry, gpointer data) {
    (void)entry;
    on_search_clicked(NULL, data);
}

/* ---------- Selección de resultado ---------- */

static void on_selection_changed(GtkTreeSelection *sel, gpointer data) {
    App *app = (App *)data;
    GtkTreeIter iter;
    GtkTreeModel *model;
    if (!gtk_tree_selection_get_selected(sel, &model, &iter)) return;

    gint idx = -1;
    gtk_tree_model_get(model, &iter, COL_INDEX, &idx, -1);
    if (idx < 0 || (guint)idx >= app->results->len) return;

    stop_playback(app);
    SongResult *song = g_ptr_array_index(app->results, idx);
    display_lyrics(app, song);

    if (song->has_synced) {
        char msg[256];
        g_snprintf(msg, sizeof(msg), "Letra sincronizada cargada: %s - %s (%u líneas con tiempo)",
            song->artist, song->track, app->lyric_lines->len);
        set_status(app, msg);
        gtk_widget_set_sensitive(app->play_button, TRUE);
        gtk_widget_set_sensitive(app->save_lrc_button, TRUE);
    } else {
        char msg[256];
        g_snprintf(msg, sizeof(msg), "Letra sin tiempos cargada: %s - %s (solo texto plano)",
            song->artist, song->track);
        set_status(app, msg);
        gtk_widget_set_sensitive(app->play_button, FALSE);
        gtk_widget_set_sensitive(app->save_lrc_button, FALSE);
    }
    gtk_widget_set_sensitive(app->save_txt_button, (song->plain_lyrics && *song->plain_lyrics) || (song->synced_lyrics && *song->synced_lyrics));
}

/* ---------- Guardar ---------- */

static SongResult *get_selected_song(App *app) {
    GtkTreeSelection *sel = gtk_tree_view_get_selection(GTK_TREE_VIEW(app->results_view));
    GtkTreeIter iter;
    GtkTreeModel *model;
    if (!gtk_tree_selection_get_selected(sel, &model, &iter)) return NULL;
    gint idx = -1;
    gtk_tree_model_get(model, &iter, COL_INDEX, &idx, -1);
    if (idx < 0 || (guint)idx >= app->results->len) return NULL;
    return g_ptr_array_index(app->results, idx);
}

static char *suggest_filename(SongResult *song, const char *ext) {
    const char *a = (song && song->artist && *song->artist) ? song->artist : "artista";
    const char *t = (song && song->track && *song->track) ? song->track : "cancion";
    char *base = g_strdup_printf("%s - %s.%s", a, t, ext);
    for (char *p = base; *p; p++) {
        if (*p == '/' || *p == '\\' || *p == ':' || *p == '*' || *p == '?' || *p == '"' || *p == '<' || *p == '>' || *p == '|')
            *p = '_';
    }
    return base;
}

static void save_text_to_file(App *app, const char *content, const char *suggested, const char *title) {
    GtkWidget *dlg = gtk_file_chooser_dialog_new(
        title,
        GTK_WINDOW(app->window),
        GTK_FILE_CHOOSER_ACTION_SAVE,
        "_Cancelar", GTK_RESPONSE_CANCEL,
        "_Guardar", GTK_RESPONSE_ACCEPT,
        NULL);
    gtk_file_chooser_set_do_overwrite_confirmation(GTK_FILE_CHOOSER(dlg), TRUE);
    gtk_file_chooser_set_current_name(GTK_FILE_CHOOSER(dlg), suggested);

    if (gtk_dialog_run(GTK_DIALOG(dlg)) == GTK_RESPONSE_ACCEPT) {
        char *filename = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dlg));
        GError *err = NULL;
        if (!g_file_set_contents(filename, content, -1, &err)) {
            char msg[512];
            g_snprintf(msg, sizeof(msg), "Error al guardar: %s", err ? err->message : "desconocido");
            set_status(app, msg);
            if (err) g_error_free(err);
        } else {
            char msg[512];
            g_snprintf(msg, sizeof(msg), "Guardado en: %s", filename);
            set_status(app, msg);
        }
        g_free(filename);
    }
    gtk_widget_destroy(dlg);
}

static void on_save_lrc(GtkButton *btn, gpointer data) {
    (void)btn;
    App *app = (App *)data;
    SongResult *song = get_selected_song(app);
    if (!song || !song->synced_lyrics || !*song->synced_lyrics) {
        set_status(app, "No hay letra sincronizada para guardar.");
        return;
    }
    char *name = suggest_filename(song, "lrc");
    save_text_to_file(app, song->synced_lyrics, name, "Guardar letra sincronizada (.lrc)");
    g_free(name);
}

static void on_save_txt(GtkButton *btn, gpointer data) {
    (void)btn;
    App *app = (App *)data;
    SongResult *song = get_selected_song(app);
    if (!song) {
        set_status(app, "No hay ninguna canción seleccionada.");
        return;
    }
    const char *content = NULL;
    gboolean free_content = FALSE;
    char *built = NULL;
    if (song->plain_lyrics && *song->plain_lyrics) {
        content = song->plain_lyrics;
    } else if (song->synced_lyrics && *song->synced_lyrics) {
        GString *gs = g_string_new(NULL);
        char **lines = g_strsplit(song->synced_lyrics, "\n", -1);
        for (int i = 0; lines[i]; i++) {
            const char *p = lines[i];
            while (*p == '[') {
                const char *end = strchr(p, ']');
                if (!end) break;
                p = end + 1;
            }
            while (*p == ' ') p++;
            g_string_append(gs, p);
            g_string_append_c(gs, '\n');
        }
        g_strfreev(lines);
        built = g_string_free(gs, FALSE);
        content = built;
        free_content = TRUE;
    } else {
        set_status(app, "No hay letra para guardar.");
        return;
    }
    char *name = suggest_filename(song, "txt");
    save_text_to_file(app, content, name, "Guardar letra como texto (.txt)");
    g_free(name);
    if (free_content) g_free(built);
}

/* ---------- Ícono y Acerca de ---------- */

static GdkPixbuf *load_app_icon_pixbuf(void) {
    const char *candidates[] = {
        "easy_karaoke_icon.png",
        "icon.png",
        "easy-karaoke.png",
        "assets/easy_karaoke_icon.png",
        "assets/icon.png",
        "/usr/share/icons/hicolor/256x256/apps/easy-karaoke.png",
        "/usr/local/share/pixmaps/easy-karaoke.png",
        NULL
    };

    for (int i = 0; candidates[i]; i++) {
        if (g_file_test(candidates[i], G_FILE_TEST_EXISTS)) {
            GError *err = NULL;
            GdkPixbuf *pb = gdk_pixbuf_new_from_file(candidates[i], &err);
            if (pb) return pb;
            if (err) g_error_free(err);
        }
    }

    GtkIconTheme *theme = gtk_icon_theme_get_default();
    if (theme) {
        GError *err = NULL;
        GdkPixbuf *pb = gtk_icon_theme_load_icon(theme, "easy-karaoke", 128, 0, &err);
        if (pb) return pb;
        if (err) g_error_free(err);
    }

    return NULL;
}

static void apply_app_icon(App *app) {
    gtk_window_set_default_icon_name("easy-karaoke");
    GdkPixbuf *pb = load_app_icon_pixbuf();
    if (pb) {
        gtk_window_set_icon(GTK_WINDOW(app->window), pb);
        g_object_unref(pb);
    }
}

static void on_about_clicked(GtkButton *btn, gpointer data) {
    (void)btn;
    App *app = (App *)data;

    const char *authors[] = {
        "Alan Rodriguez <taketoalan@gmail.com>",
        NULL
    };

    GtkWidget *about = gtk_about_dialog_new();
    gtk_window_set_transient_for(GTK_WINDOW(about), GTK_WINDOW(app->window));
    gtk_window_set_modal(GTK_WINDOW(about), TRUE);

    gtk_about_dialog_set_program_name(GTK_ABOUT_DIALOG(about), "Easy Karaoke");
    gtk_about_dialog_set_version(GTK_ABOUT_DIALOG(about), "v1.56");
    gtk_about_dialog_set_comments(GTK_ABOUT_DIALOG(about),
        "Descargador y previsualizador de letras sincronizadas (LRC) usando lrclib.net.\n"
        "@Open Code Big Pickle @ Gemini Ai");
    gtk_about_dialog_set_authors(GTK_ABOUT_DIALOG(about), authors);
    gtk_about_dialog_set_website(GTK_ABOUT_DIALOG(about), "https://lrclib.net");
    gtk_about_dialog_set_website_label(GTK_ABOUT_DIALOG(about), "LRCLIB API");

    GdkPixbuf *logo = load_app_icon_pixbuf();
    if (logo) {
        GdkPixbuf *scaled = gdk_pixbuf_scale_simple(logo, 96, 96, GDK_INTERP_BILINEAR);
        gtk_about_dialog_set_logo(GTK_ABOUT_DIALOG(about), scaled ? scaled : logo);
        if (scaled) g_object_unref(scaled);
        g_object_unref(logo);
    }

    gtk_dialog_run(GTK_DIALOG(about));
    gtk_widget_destroy(about);
}

/* ---------- UI ---------- */

static void on_destroy(GtkWidget *w, gpointer data) {
    (void)w;
    App *app = (App *)data;
    stop_playback(app);
    gtk_main_quit();
}

static void build_ui(App *app) {
    app->window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(app->window), "Easy Karaoke v1.56");
    gtk_window_set_default_size(GTK_WINDOW(app->window), 980, 700);
    apply_app_icon(app);
    g_signal_connect(app->window, "destroy", G_CALLBACK(on_destroy), app);

    GtkWidget *vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_container_set_border_width(GTK_CONTAINER(vbox), 10);
    gtk_container_add(GTK_CONTAINER(app->window), vbox);

    /* encabezado + botón Acerca de */
    GtkWidget *header_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_box_pack_start(GTK_BOX(vbox), header_box, FALSE, FALSE, 0);

    GtkWidget *title_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_box_pack_start(GTK_BOX(header_box), title_box, TRUE, TRUE, 0);

    GtkWidget *title = gtk_label_new(NULL);
    gtk_label_set_markup(GTK_LABEL(title),
        "<span size='x-large' weight='bold'>Easy Karaoke v1.56</span>");
    gtk_widget_set_halign(title, GTK_ALIGN_START);
    gtk_box_pack_start(GTK_BOX(title_box), title, FALSE, FALSE, 0);

    GtkWidget *subtitle = gtk_label_new(
        "Busca por artista y canción. Fuente: lrclib.net (letras sincronizadas en formato LRC).");
    gtk_widget_set_halign(subtitle, GTK_ALIGN_START);
    gtk_label_set_line_wrap(GTK_LABEL(subtitle), TRUE);
    gtk_box_pack_start(GTK_BOX(title_box), subtitle, FALSE, FALSE, 0);

    app->about_button = gtk_button_new_with_label("Acerca de");
    gtk_widget_set_valign(app->about_button, GTK_ALIGN_CENTER);
    g_signal_connect(app->about_button, "clicked", G_CALLBACK(on_about_clicked), app);
    gtk_box_pack_end(GTK_BOX(header_box), app->about_button, FALSE, FALSE, 0);

    /* formulario de búsqueda */
    GtkWidget *search_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_box_pack_start(GTK_BOX(vbox), search_box, FALSE, FALSE, 0);

    GtkWidget *artist_lbl = gtk_label_new("Artista:");
    gtk_box_pack_start(GTK_BOX(search_box), artist_lbl, FALSE, FALSE, 0);
    app->artist_entry = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(app->artist_entry), "Ej: Coldplay");
    gtk_widget_set_hexpand(app->artist_entry, TRUE);
    g_signal_connect(app->artist_entry, "activate", G_CALLBACK(on_entry_activate), app);
    gtk_box_pack_start(GTK_BOX(search_box), app->artist_entry, TRUE, TRUE, 0);

    GtkWidget *track_lbl = gtk_label_new("Canción:");
    gtk_box_pack_start(GTK_BOX(search_box), track_lbl, FALSE, FALSE, 0);
    app->track_entry = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(app->track_entry), "Ej: Yellow");
    gtk_widget_set_hexpand(app->track_entry, TRUE);
    g_signal_connect(app->track_entry, "activate", G_CALLBACK(on_entry_activate), app);
    gtk_box_pack_start(GTK_BOX(search_box), app->track_entry, TRUE, TRUE, 0);

    app->search_button = gtk_button_new_with_label("Buscar");
    g_signal_connect(app->search_button, "clicked", G_CALLBACK(on_search_clicked), app);
    gtk_box_pack_start(GTK_BOX(search_box), app->search_button, FALSE, FALSE, 0);

    /* panel principal: resultados arriba, letra abajo */
    GtkWidget *paned = gtk_paned_new(GTK_ORIENTATION_VERTICAL);
    gtk_box_pack_start(GTK_BOX(vbox), paned, TRUE, TRUE, 0);

    GtkWidget *results_frame = gtk_frame_new("Resultados");
    gtk_paned_pack1(GTK_PANED(paned), results_frame, FALSE, FALSE);

    GtkWidget *results_scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(results_scroll),
        GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_size_request(results_scroll, -1, 180);
    gtk_container_add(GTK_CONTAINER(results_frame), results_scroll);

    app->results_store = gtk_list_store_new(N_COLS,
        G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_INT);
    app->results_view = gtk_tree_view_new_with_model(GTK_TREE_MODEL(app->results_store));
    gtk_tree_view_set_headers_visible(GTK_TREE_VIEW(app->results_view), TRUE);

    struct { const char *title; int col; int expand; } cols[] = {
        {"Canción", COL_TRACK, 1},
        {"Artista", COL_ARTIST, 1},
        {"Álbum", COL_ALBUM, 1},
        {"Duración", COL_DURATION, 0},
        {"Sincronizada", COL_SYNCED, 0},
    };
    for (int i = 0; i < 5; i++) {
        GtkCellRenderer *renderer = gtk_cell_renderer_text_new();
        if (cols[i].expand) g_object_set(renderer, "ellipsize", PANGO_ELLIPSIZE_END, NULL);
        GtkTreeViewColumn *col = gtk_tree_view_column_new_with_attributes(
            cols[i].title, renderer, "text", cols[i].col, NULL);
        gtk_tree_view_column_set_resizable(col, TRUE);
        gtk_tree_view_column_set_expand(col, cols[i].expand);
        if (cols[i].col == COL_TRACK) gtk_tree_view_column_set_min_width(col, 200);
        if (cols[i].col == COL_ARTIST) gtk_tree_view_column_set_min_width(col, 150);
        gtk_tree_view_append_column(GTK_TREE_VIEW(app->results_view), col);
    }

    GtkTreeSelection *sel = gtk_tree_view_get_selection(GTK_TREE_VIEW(app->results_view));
    g_signal_connect(sel, "changed", G_CALLBACK(on_selection_changed), app);

    gtk_container_add(GTK_CONTAINER(results_scroll), app->results_view);

    GtkWidget *lyrics_frame = gtk_frame_new("Letra (con tiempos si está disponible)");
    gtk_paned_pack2(GTK_PANED(paned), lyrics_frame, TRUE, FALSE);

    GtkWidget *lyrics_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_container_set_border_width(GTK_CONTAINER(lyrics_box), 6);
    gtk_container_add(GTK_CONTAINER(lyrics_frame), lyrics_box);

    GtkWidget *controls = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_box_pack_start(GTK_BOX(lyrics_box), controls, FALSE, FALSE, 0);

    app->play_button = gtk_button_new_with_label("▶ Vista previa");
    gtk_widget_set_sensitive(app->play_button, FALSE);
    g_signal_connect(app->play_button, "clicked", G_CALLBACK(on_play_clicked), app);
    gtk_box_pack_start(GTK_BOX(controls), app->play_button, FALSE, FALSE, 0);

    app->stop_button = gtk_button_new_with_label("■ Detener");
    g_signal_connect(app->stop_button, "clicked", G_CALLBACK(on_stop_clicked), app);
    gtk_box_pack_start(GTK_BOX(controls), app->stop_button, FALSE, FALSE, 0);

    app->time_label = gtk_label_new("Tiempo: 00:00.00");
    gtk_widget_set_halign(app->time_label, GTK_ALIGN_START);
    gtk_box_pack_start(GTK_BOX(controls), app->time_label, FALSE, FALSE, 10);

    GtkWidget *spacer = gtk_label_new("");
    gtk_widget_set_hexpand(spacer, TRUE);
    gtk_box_pack_start(GTK_BOX(controls), spacer, TRUE, TRUE, 0);

    app->save_lrc_button = gtk_button_new_with_label("Guardar .lrc");
    gtk_widget_set_sensitive(app->save_lrc_button, FALSE);
    g_signal_connect(app->save_lrc_button, "clicked", G_CALLBACK(on_save_lrc), app);
    gtk_box_pack_start(GTK_BOX(controls), app->save_lrc_button, FALSE, FALSE, 0);

    app->save_txt_button = gtk_button_new_with_label("Guardar .txt");
    gtk_widget_set_sensitive(app->save_txt_button, FALSE);
    g_signal_connect(app->save_txt_button, "clicked", G_CALLBACK(on_save_txt), app);
    gtk_box_pack_start(GTK_BOX(controls), app->save_txt_button, FALSE, FALSE, 0);

    GtkWidget *lyrics_scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(lyrics_scroll),
        GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_vexpand(lyrics_scroll, TRUE);
    gtk_box_pack_start(GTK_BOX(lyrics_box), lyrics_scroll, TRUE, TRUE, 0);

    app->lyrics_view = gtk_text_view_new();
    gtk_text_view_set_editable(GTK_TEXT_VIEW(app->lyrics_view), FALSE);
    gtk_text_view_set_cursor_visible(GTK_TEXT_VIEW(app->lyrics_view), FALSE);
    gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(app->lyrics_view), GTK_WRAP_WORD_CHAR);
    gtk_text_view_set_left_margin(GTK_TEXT_VIEW(app->lyrics_view), 10);
    gtk_text_view_set_right_margin(GTK_TEXT_VIEW(app->lyrics_view), 10);
    gtk_text_view_set_top_margin(GTK_TEXT_VIEW(app->lyrics_view), 10);
    gtk_text_view_set_bottom_margin(GTK_TEXT_VIEW(app->lyrics_view), 10);
    gtk_container_add(GTK_CONTAINER(lyrics_scroll), app->lyrics_view);

    app->status_label = gtk_label_new("Listo. Ingresa artista y canción y pulsa Buscar.");
    gtk_widget_set_halign(app->status_label, GTK_ALIGN_START);
    gtk_label_set_line_wrap(GTK_LABEL(app->status_label), TRUE);
    gtk_box_pack_start(GTK_BOX(vbox), app->status_label, FALSE, FALSE, 0);
}

int main(int argc, char *argv[]) {
    curl_global_init(CURL_GLOBAL_DEFAULT);
    gtk_init(&argc, &argv);

    App *app = g_new0(App, 1);
    app->results = g_ptr_array_new_with_free_func(free_song_result);
    app->lyric_lines = g_ptr_array_new_with_free_func(free_lyric_line);
    app->current_line = -1;
    app->playing = FALSE;
    app->searching = FALSE;

    build_ui(app);
    gtk_widget_show_all(app->window);

    gtk_main();

    stop_playback(app);
    clear_results(app);
    clear_lyric_lines(app);
    g_ptr_array_unref(app->results);
    g_ptr_array_unref(app->lyric_lines);
    g_free(app);

    curl_global_cleanup();
    return 0;
}