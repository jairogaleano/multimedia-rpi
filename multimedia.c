/*
 * Proyecto Multimedia Unificado — Raspberry Pi 3B (versión en C)
 *
 * Controla en un único proceso ligero (~2-4 MB RAM):
 *   * Pantalla OLED SSD1306 por /dev/i2c-1 (128x64, 0x3C) con FreeType2
 *   * Botones GPIO (negro 17, blanco 27) por /dev/gpiochip0 (<linux/gpio.h>)
 *   * Cliente MPD por socket TCP directo (sin subprocesos mpc)
 *   * Visualizador CAVA on-demand en hilo lector
 *   * Sonidos TTS (mpg123) en cola secuencial no bloqueante
 *
 * Compilar en Raspberry Pi:
 *   sudo apt install -y build-essential libfreetype-dev pkg-config
 *   make
 */

#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <linux/gpio.h>
#include <linux/i2c-dev.h>
#include <math.h>
#include <net/if.h>
#include <netdb.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <ft2build.h>
#include FT_FREETYPE_H

#define MAX_BARS 64
#define MAX_MENU_OPTS 8
#define MAX_PATH_LEN 512
#define MAX_STR_LEN 256
#define SOUND_QUEUE_CAP 16
#define SOUND_MAX_CLIPS 4

/* Margen que CAVA sigue vivo tras pausar/parar MPD antes de apagarlo.
   Mientras MPD reproduce, CAVA debe estar SIEMPRE leyendo /tmp/mpd.fifo:
   si no se drena, el pipe se llena (64 KB ≈ 0,37 s) y la salida fifo de MPD
   descarta audio en silencio, dejando el visualizador atrás respecto al audio. */
#define CAVA_STOP_GRACE_SECONDS 10.0
#define OLED_IDLE_DEFAULT_SECONDS 600.0

/* OLED SSD1306: 128x64 como maximo (framebuffer estatico de 1024 B). */
#define OLED_MAX_WIDTH 128
#define OLED_MAX_PAGES 8
#define GLYPH_CACHE_SLOTS 192

/* ------------------------------------------------------------------------- */
/* Utilidades de tiempo y log                                                */
/* ------------------------------------------------------------------------- */
static double now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static void log_msg(const char *fmt, ...) {
    time_t t = time(NULL);
    struct tm tm_now;
    localtime_r(&t, &tm_now);
    printf("[%02d:%02d:%02d] ", tm_now.tm_hour, tm_now.tm_min, tm_now.tm_sec);
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
    fflush(stdout);
}

static void sleep_sec(double sec) {
    if (sec <= 0.0) return;
    struct timespec req;
    req.tv_sec = (time_t)sec;
    req.tv_nsec = (long)((sec - (double)req.tv_sec) * 1e9);
    if (req.tv_nsec < 0) req.tv_nsec = 0;
    if (req.tv_nsec >= 1000000000L) {
        req.tv_sec += 1;
        req.tv_nsec -= 1000000000L;
    }
    nanosleep(&req, NULL);
}

static bool binary_exists(const char *name) {
    if (!name || !*name) return false;
    if (strchr(name, '/')) {
        return access(name, X_OK) == 0;
    }
    const char *path_env = getenv("PATH");
    if (!path_env) path_env = "/usr/local/bin:/usr/bin:/bin";
    char *copy = strdup(path_env);
    if (!copy) return false;
    bool found = false;
    char *saveptr = NULL;
    for (char *dir = strtok_r(copy, ":", &saveptr); dir; dir = strtok_r(NULL, ":", &saveptr)) {
        char full[MAX_PATH_LEN];
        snprintf(full, sizeof(full), "%s/%s", *dir ? dir : ".", name);
        if (access(full, X_OK) == 0) {
            found = true;
            break;
        }
    }
    free(copy);
    return found;
}

/* ------------------------------------------------------------------------- */
/* Configuración (compatible con config.yaml)                                */
/* ------------------------------------------------------------------------- */
typedef struct {
    int oled_addr;
    int oled_width;
    int oled_height;
    int oled_bus;
    double oled_idle_seconds;

    int gpio_black;
    int gpio_white;
    int gpio_red;
    double gpio_debounce;
    double gpio_long_press;
    double gpio_min_press;
    double gpio_both_window;
    double gpio_poll_interval;

    char mpd_host[128];
    int mpd_port;
    char mpd_hcjb_url[MAX_STR_LEN];
    char mpd_favorite_artist[128];
    char mpd_library_path[128];

    int ui_bars_seconds;
    int ui_info_seconds_per_page;
    double ui_sleep_bars;
    double ui_sleep_info;
    double ui_sleep_mpd_scroll;
    double ui_ttl_mpd;
    double ui_check_mpd_interval;
    char ui_ssd_mount_path[MAX_PATH_LEN];

    char audio_sounds_dir[MAX_PATH_LEN];
    char audio_mpg123[128];

    char cava_config[MAX_PATH_LEN];
    char cava_fifo[MAX_PATH_LEN];
    int cava_num_bars;
    int cava_ascii_max;

    char menu_options[MAX_MENU_OPTS][64];
    int menu_count;
} AppConfig;

static char *trim_ws(char *s) {
    while (*s && isspace((unsigned char)*s)) s++;
    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1])) {
        s[--len] = '\0';
    }
    return s;
}

static void strip_quotes(char *s) {
    size_t len = strlen(s);
    if (len >= 2 && ((s[0] == '"' && s[len - 1] == '"') || (s[0] == '\'' && s[len - 1] == '\''))) {
        memmove(s, s + 1, len - 2);
        s[len - 2] = '\0';
    }
}

static void strip_yaml_comment(char *s) {
    bool in_sq = false, in_dq = false;
    for (size_t i = 0; s[i]; i++) {
        if (s[i] == '\'' && !in_dq) in_sq = !in_sq;
        else if (s[i] == '"' && !in_sq) in_dq = !in_dq;
        else if (s[i] == '#' && !in_sq && !in_dq) {
            if (i == 0 || isspace((unsigned char)s[i - 1])) {
                s[i] = '\0';
                break;
            }
        }
    }
}

static void get_base_dir(char *out, size_t out_sz) {
    char exe[MAX_PATH_LEN];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n > 0) {
        exe[n] = '\0';
        char *slash = strrchr(exe, '/');
        if (slash) {
            *slash = '\0';
            snprintf(out, out_sz, "%s", exe);
            return;
        }
    }
    snprintf(out, out_sz, ".");
}

static void config_init_defaults(AppConfig *cfg, const char *base_dir) {
    memset(cfg, 0, sizeof(*cfg));
    cfg->oled_addr = 0x3C;
    cfg->oled_width = 128;
    cfg->oled_height = 64;
    cfg->oled_bus = 1;
    cfg->oled_idle_seconds = OLED_IDLE_DEFAULT_SECONDS;

    cfg->gpio_black = 17;
    cfg->gpio_white = 27;
    cfg->gpio_red = 5;
    cfg->gpio_debounce = 0.12;
    cfg->gpio_long_press = 1.0;
    cfg->gpio_min_press = 0.04;
    cfg->gpio_both_window = 0.20;
    cfg->gpio_poll_interval = 0.05;

    snprintf(cfg->mpd_host, sizeof(cfg->mpd_host), "localhost");
    cfg->mpd_port = 6600;
    snprintf(cfg->mpd_hcjb_url, sizeof(cfg->mpd_hcjb_url), "https://streamingecuador.net:8287/hcjb");
    snprintf(cfg->mpd_favorite_artist, sizeof(cfg->mpd_favorite_artist), "Mägo de Oz");
    snprintf(cfg->mpd_library_path, sizeof(cfg->mpd_library_path), "biblioteca");

    cfg->ui_bars_seconds = 60;
    cfg->ui_info_seconds_per_page = 4;
    cfg->ui_sleep_bars = 0.04;
    cfg->ui_sleep_info = 0.30;
    cfg->ui_sleep_mpd_scroll = 0.08;
    cfg->ui_ttl_mpd = 2.0;
    cfg->ui_check_mpd_interval = 5.0;
    snprintf(cfg->ui_ssd_mount_path, sizeof(cfg->ui_ssd_mount_path), "/mnt/ssd-old");

    snprintf(cfg->audio_sounds_dir, sizeof(cfg->audio_sounds_dir), "%.490s/sounds", base_dir);
    snprintf(cfg->audio_mpg123, sizeof(cfg->audio_mpg123), "mpg123");

    snprintf(cfg->cava_config, sizeof(cfg->cava_config), "/home/plex/.config/cava/config");
    snprintf(cfg->cava_fifo, sizeof(cfg->cava_fifo), "/tmp/mpd.fifo");
    cfg->cava_num_bars = 12;
    cfg->cava_ascii_max = 62;

    const char *def_opts[] = {"Radio HCJB", "Favoritos", "Aleatorio todo", "Volumen", "Detener"};
    cfg->menu_count = 5;
    for (int i = 0; i < 5; i++) {
        snprintf(cfg->menu_options[i], sizeof(cfg->menu_options[i]), "%s", def_opts[i]);
    }
}

static void config_load_yaml(AppConfig *cfg, const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return;

    char line[512];
    char section[64] = "";
    bool in_menu_list = false;

    while (fgets(line, sizeof(line), f)) {
        strip_yaml_comment(line);
        int indent = 0;
        while (line[indent] == ' ') indent++;
        char *t = trim_ws(line);
        if (*t == '\0') continue;

        if (in_menu_list && t[0] == '-' && (t[1] == ' ' || t[1] == '\t')) {
            char *item = trim_ws(t + 1);
            strip_quotes(item);
            if (cfg->menu_count < MAX_MENU_OPTS && *item) {
                snprintf(cfg->menu_options[cfg->menu_count++], 64, "%s", item);
            }
            continue;
        }

        char *colon = strchr(t, ':');
        if (!colon) continue;
        *colon = '\0';
        char *key = trim_ws(t);
        char *val = trim_ws(colon + 1);

        if (indent == 0 && *val == '\0') {
            snprintf(section, sizeof(section), "%s", key);
            in_menu_list = false;
            continue;
        }

        if (strcmp(section, "menu") == 0 && strcmp(key, "options") == 0) {
            cfg->menu_count = 0;
            if (*val == '[') {
                char *p = val + 1;
                char *end = strrchr(p, ']');
                if (end) *end = '\0';
                char *tok = strtok(p, ",");
                while (tok && cfg->menu_count < MAX_MENU_OPTS) {
                    char *it = trim_ws(tok);
                    strip_quotes(it);
                    if (*it) snprintf(cfg->menu_options[cfg->menu_count++], 64, "%s", it);
                    tok = strtok(NULL, ",");
                }
                in_menu_list = false;
            } else if (*val == '\0') {
                in_menu_list = true;
            }
            continue;
        }
        in_menu_list = false;
        strip_quotes(val);

        if (strcmp(section, "oled") == 0) {
            if (strcmp(key, "i2c_address") == 0) cfg->oled_addr = (int)strtol(val, NULL, 0);
            else if (strcmp(key, "width") == 0) cfg->oled_width = atoi(val);
            else if (strcmp(key, "height") == 0) cfg->oled_height = atoi(val);
            else if (strcmp(key, "i2c_bus") == 0) cfg->oled_bus = atoi(val);
            else if (strcmp(key, "idle_seconds") == 0) cfg->oled_idle_seconds = strtod(val, NULL);
        } else if (strcmp(section, "gpio") == 0) {
            if (strcmp(key, "btn_black") == 0) cfg->gpio_black = atoi(val);
            else if (strcmp(key, "btn_white") == 0) cfg->gpio_white = atoi(val);
            else if (strcmp(key, "btn_red") == 0) cfg->gpio_red = atoi(val);
            else if (strcmp(key, "debounce") == 0) cfg->gpio_debounce = atof(val);
            else if (strcmp(key, "long_press") == 0) cfg->gpio_long_press = atof(val);
            else if (strcmp(key, "min_press") == 0) cfg->gpio_min_press = atof(val);
            else if (strcmp(key, "both_window") == 0) cfg->gpio_both_window = atof(val);
            else if (strcmp(key, "poll_interval") == 0) cfg->gpio_poll_interval = atof(val);
        } else if (strcmp(section, "mpd") == 0) {
            if (strcmp(key, "host") == 0) snprintf(cfg->mpd_host, sizeof(cfg->mpd_host), "%s", val);
            else if (strcmp(key, "port") == 0) cfg->mpd_port = atoi(val);
            else if (strcmp(key, "hcjb_url") == 0) snprintf(cfg->mpd_hcjb_url, sizeof(cfg->mpd_hcjb_url), "%s", val);
            else if (strcmp(key, "favorite_artist") == 0) snprintf(cfg->mpd_favorite_artist, sizeof(cfg->mpd_favorite_artist), "%s", val);
            else if (strcmp(key, "library_path") == 0) snprintf(cfg->mpd_library_path, sizeof(cfg->mpd_library_path), "%s", val);
        } else if (strcmp(section, "ui") == 0) {
            if (strcmp(key, "bars_seconds") == 0) cfg->ui_bars_seconds = atoi(val);
            else if (strcmp(key, "info_seconds_per_page") == 0) cfg->ui_info_seconds_per_page = atoi(val);
            else if (strcmp(key, "sleep_bars") == 0) cfg->ui_sleep_bars = atof(val);
            else if (strcmp(key, "sleep_info") == 0) cfg->ui_sleep_info = atof(val);
            else if (strcmp(key, "sleep_mpd_scroll") == 0) cfg->ui_sleep_mpd_scroll = atof(val);
            else if (strcmp(key, "ttl_mpd") == 0) cfg->ui_ttl_mpd = atof(val);
            else if (strcmp(key, "check_mpd_interval") == 0) cfg->ui_check_mpd_interval = atof(val);
            else if (strcmp(key, "ssd_mount_path") == 0) snprintf(cfg->ui_ssd_mount_path, sizeof(cfg->ui_ssd_mount_path), "%s", val);
        } else if (strcmp(section, "audio") == 0) {
            if (strcmp(key, "sounds_dir") == 0) snprintf(cfg->audio_sounds_dir, sizeof(cfg->audio_sounds_dir), "%s", val);
            else if (strcmp(key, "mpg123") == 0) snprintf(cfg->audio_mpg123, sizeof(cfg->audio_mpg123), "%s", val);
        } else if (strcmp(section, "cava") == 0) {
            if (strcmp(key, "config") == 0) snprintf(cfg->cava_config, sizeof(cfg->cava_config), "%s", val);
            else if (strcmp(key, "fifo") == 0) snprintf(cfg->cava_fifo, sizeof(cfg->cava_fifo), "%s", val);
            else if (strcmp(key, "num_bars") == 0) cfg->cava_num_bars = atoi(val);
            else if (strcmp(key, "ascii_max_range") == 0) cfg->cava_ascii_max = atoi(val);
        }
    }
    fclose(f);
    if (cfg->cava_num_bars < 1) cfg->cava_num_bars = 12;
    if (cfg->cava_num_bars > MAX_BARS) cfg->cava_num_bars = MAX_BARS;
    if (cfg->menu_count == 0) {
        snprintf(cfg->menu_options[0], 64, "Radio HCJB");
        cfg->menu_count = 1;
    }
    /* El framebuffer es estatico (OLED_MAX_WIDTH x OLED_MAX_PAGES), asi que un
       width/height absurdo en el YAML desbordaria al dibujar. Se acota aqui. */
    if (cfg->oled_width < 1) cfg->oled_width = OLED_MAX_WIDTH;
    if (cfg->oled_width > OLED_MAX_WIDTH) cfg->oled_width = OLED_MAX_WIDTH;
    if (cfg->oled_height < 8) cfg->oled_height = OLED_MAX_PAGES * 8;
    if (cfg->oled_height > OLED_MAX_PAGES * 8) cfg->oled_height = OLED_MAX_PAGES * 8;
    cfg->oled_height = (cfg->oled_height / 8) * 8;
    if (cfg->oled_height < 8) cfg->oled_height = 8;
}

/* ------------------------------------------------------------------------- */
/* Pantalla OLED SSD1306 + FreeType2                                         */
/* ------------------------------------------------------------------------- */
typedef enum {
    FONT_NORMAL = 0,
    FONT_BOLD,
    FONT_MEDIA,
    FONT_IP,
    FONT_GRANDE,
    FONT_BOLD_MEDIA,
    FONT_COUNT
} FontId;

#define GLYPH_CACHE_SLOTS 192

/* Glifo ya rasterizado por FreeType, guardado para no volver a medirlo ni a
   renderizarlo. Importante en oled_truncate(), que re-mide cada prefijo
   candidato, y en cada repintado del texto de MPD. */
typedef struct {
    bool used;
    uint32_t codepoint;
    int bitmap_left;
    int bitmap_top;
    int width;
    int rows;
    int pitch;
    unsigned pixel_mode;
    long advance_x;
    uint8_t *bitmap;
    size_t bitmap_cap;
} GlyphEntry;

typedef struct {
    int i2c_fd;
    int width;
    int height;
    int pages;
    uint8_t fb[1024];
    uint8_t last_fb[1024];
    bool has_last_fb;
    double override_until;

    FT_Library ft;
    FT_Face faces[FONT_COUNT];
    bool ft_ok;
    GlyphEntry *glyphs[FONT_COUNT];
    GlyphEntry scratch;

    char mpd_scroll_text[MAX_STR_LEN];
    int mpd_scroll_width;
    int mpd_scroll_x;
    double mpd_scroll_last;
    bool mpd_scroll_done;
    double mpd_scroll_done_time;

    double peak_bars[MAX_BARS];
    double peak_last_ts;
} OLEDDisplay;

static int ssd1306_cmd(int fd, uint8_t cmd) {
    uint8_t pkt[2] = {0x00, cmd};
    return (write(fd, pkt, 2) == 2) ? 0 : -1;
}

static int ssd1306_cmds(int fd, const uint8_t *cmds, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (ssd1306_cmd(fd, cmds[i]) < 0) return -1;
    }
    return 0;
}

static uint32_t utf8_next(const char **p) {
    const unsigned char *s = (const unsigned char *)(*p);
    if (!*s) return 0;
    uint32_t cp;
    if (s[0] < 0x80) {
        cp = s[0];
        *p += 1;
    } else if ((s[0] & 0xE0) == 0xC0 && s[1]) {
        cp = ((uint32_t)(s[0] & 0x1F) << 6) | (s[1] & 0x3F);
        *p += 2;
    } else if ((s[0] & 0xF0) == 0xE0 && s[1] && s[2]) {
        cp = ((uint32_t)(s[0] & 0x0F) << 12) | ((uint32_t)(s[1] & 0x3F) << 6) | (s[2] & 0x3F);
        *p += 3;
    } else if ((s[0] & 0xF8) == 0xF0 && s[1] && s[2] && s[3]) {
        cp = ((uint32_t)(s[0] & 0x07) << 18) | ((uint32_t)(s[1] & 0x3F) << 12) |
             ((uint32_t)(s[2] & 0x3F) << 6) | (s[3] & 0x3F);
        *p += 4;
    } else {
        cp = '?';
        *p += 1;
    }
    return cp;
}

static void oled_clear_fb(OLEDDisplay *d) {
    memset(d->fb, 0, sizeof(d->fb));
}

static inline void oled_pixel(OLEDDisplay *d, int x, int y, bool on) {
    if (x < 0 || x >= d->width || y < 0 || y >= d->height) return;
    int idx = x + (y >> 3) * d->width;
    uint8_t mask = (uint8_t)(1U << (y & 7));
    if (on) d->fb[idx] |= mask;
    else d->fb[idx] &= (uint8_t)~mask;
}

static void oled_fill_rect(OLEDDisplay *d, int x, int y, int w, int h, bool on) {
    for (int yy = y; yy < y + h; yy++) {
        for (int xx = x; xx < x + w; xx++) {
            oled_pixel(d, xx, yy, on);
        }
    }
}

static void oled_hline_color(OLEDDisplay *d, int x0, int x1, int y, bool on) {
    for (int x = x0; x <= x1; x++) oled_pixel(d, x, y, on);
}

static void oled_hline(OLEDDisplay *d, int x0, int x1, int y) {
    oled_hline_color(d, x0, x1, y, true);
}

static void oled_dotted_hline(OLEDDisplay *d, int x0, int x1, int y) {
    for (int x = x0; x <= x1; x += 2) oled_pixel(d, x, y, true);
}

static void oled_fill_round_rect(OLEDDisplay *d, int x, int y, int w, int h, int r, bool on) {
    if (w <= 0 || h <= 0) return;
    if (r <= 0) {
        oled_fill_rect(d, x, y, w, h, on);
        return;
    }
    for (int yy = 0; yy < h; yy++) {
        int inset = 0;
        if (yy == 0 || yy == h - 1) inset = (r >= 2) ? 2 : 1;
        else if (r >= 3 && (yy == 1 || yy == h - 2)) inset = 1;
        if (inset * 2 < w) {
            oled_hline_color(d, x + inset, x + w - 1 - inset, y + yy, on);
        }
    }
}

static void oled_draw_round_rect(OLEDDisplay *d, int x, int y, int w, int h, int r) {
    if (w <= 2 || h <= 2) return;
    int ins = (r >= 2) ? 2 : 1;
    oled_hline(d, x + ins, x + w - 1 - ins, y);
    oled_hline(d, x + ins, x + w - 1 - ins, y + h - 1);
    for (int yy = ins; yy < h - ins; yy++) {
        oled_pixel(d, x, y + yy, true);
        oled_pixel(d, x + w - 1, y + yy, true);
    }
    if (r >= 2) {
        oled_pixel(d, x + 1, y + 1, true);
        oled_pixel(d, x + w - 2, y + 1, true);
        oled_pixel(d, x + 1, y + h - 2, true);
        oled_pixel(d, x + w - 2, y + h - 2, true);
    }
}

static void oled_fill_triangle(OLEDDisplay *d, int x0, int y0, int x1, int y1, int x2, int y2) {
    int minx = x0 < x1 ? (x0 < x2 ? x0 : x2) : (x1 < x2 ? x1 : x2);
    int maxx = x0 > x1 ? (x0 > x2 ? x0 : x2) : (x1 > x2 ? x1 : x2);
    int miny = y0 < y1 ? (y0 < y2 ? y0 : y2) : (y1 < y2 ? y1 : y2);
    int maxy = y0 > y1 ? (y0 > y2 ? y0 : y2) : (y1 > y2 ? y1 : y2);
    for (int y = miny; y <= maxy; y++) {
        for (int x = minx; x <= maxx; x++) {
            int e0 = (x1 - x0) * (y - y0) - (y1 - y0) * (x - x0);
            int e1 = (x2 - x1) * (y - y1) - (y2 - y1) * (x - x1);
            int e2 = (x0 - x2) * (y - y2) - (y0 - y2) * (x - x2);
            if ((e0 >= 0 && e1 >= 0 && e2 >= 0) || (e0 <= 0 && e1 <= 0 && e2 <= 0)) {
                oled_pixel(d, x, y, true);
            }
        }
    }
}

static void oled_draw_arc(OLEDDisplay *d, int cx, int cy, int r, double deg_start, double deg_end) {
    const double pi = 3.14159265358979323846;
    for (double deg = deg_start; deg <= deg_end; deg += 4.0) {
        double rad = deg * pi / 180.0;
        int x = cx + (int)lround((double)r * cos(rad));
        int y = cy + (int)lround((double)r * sin(rad));
        oled_pixel(d, x, y, true);
    }
}

static const uint8_t FONT5X7[95][5] = {
    {0x00,0x00,0x00,0x00,0x00}, {0x00,0x00,0x5F,0x00,0x00}, {0x00,0x07,0x00,0x07,0x00},
    {0x14,0x7F,0x14,0x7F,0x14}, {0x24,0x2A,0x7F,0x2A,0x12}, {0x23,0x13,0x08,0x64,0x62},
    {0x36,0x49,0x55,0x22,0x50}, {0x00,0x05,0x03,0x00,0x00}, {0x00,0x1C,0x22,0x41,0x00},
    {0x00,0x41,0x22,0x1C,0x00}, {0x14,0x08,0x3E,0x08,0x14}, {0x08,0x08,0x3E,0x08,0x08},
    {0x00,0x50,0x30,0x00,0x00}, {0x08,0x08,0x08,0x08,0x08}, {0x00,0x60,0x60,0x00,0x00},
    {0x20,0x10,0x08,0x04,0x02}, {0x3E,0x51,0x49,0x45,0x3E}, {0x00,0x42,0x7F,0x40,0x00},
    {0x42,0x61,0x51,0x49,0x46}, {0x21,0x41,0x45,0x4B,0x31}, {0x18,0x14,0x12,0x7F,0x10},
    {0x27,0x45,0x45,0x45,0x39}, {0x3C,0x4A,0x49,0x49,0x30}, {0x01,0x71,0x09,0x05,0x03},
    {0x36,0x49,0x49,0x49,0x36}, {0x06,0x49,0x49,0x29,0x1E}, {0x00,0x36,0x36,0x00,0x00},
    {0x00,0x56,0x36,0x00,0x00}, {0x08,0x14,0x22,0x41,0x00}, {0x14,0x14,0x14,0x14,0x14},
    {0x00,0x41,0x22,0x14,0x08}, {0x02,0x01,0x51,0x09,0x06}, {0x32,0x49,0x79,0x41,0x3E},
    {0x7E,0x11,0x11,0x11,0x7E}, {0x7F,0x49,0x49,0x49,0x36}, {0x3E,0x41,0x41,0x41,0x22},
    {0x7F,0x41,0x41,0x22,0x1C}, {0x7F,0x49,0x49,0x49,0x41}, {0x7F,0x09,0x09,0x09,0x01},
    {0x3E,0x41,0x49,0x49,0x7A}, {0x7F,0x08,0x08,0x08,0x7F}, {0x00,0x41,0x7F,0x41,0x00},
    {0x20,0x40,0x41,0x3F,0x01}, {0x7F,0x08,0x14,0x22,0x41}, {0x7F,0x40,0x40,0x40,0x40},
    {0x7F,0x02,0x0C,0x02,0x7F}, {0x7F,0x04,0x08,0x10,0x7F}, {0x3E,0x41,0x41,0x41,0x3E},
    {0x7F,0x09,0x09,0x09,0x06}, {0x3E,0x41,0x51,0x21,0x5E}, {0x7F,0x09,0x19,0x29,0x46},
    {0x46,0x49,0x49,0x49,0x31}, {0x01,0x01,0x7F,0x01,0x01}, {0x3F,0x40,0x40,0x40,0x3F},
    {0x1F,0x20,0x40,0x20,0x1F}, {0x3F,0x40,0x38,0x40,0x3F}, {0x63,0x14,0x08,0x14,0x63},
    {0x07,0x08,0x70,0x08,0x07}, {0x61,0x51,0x49,0x45,0x43}, {0x00,0x7F,0x41,0x41,0x00},
    {0x02,0x04,0x08,0x10,0x20}, {0x00,0x41,0x41,0x7F,0x00}, {0x04,0x02,0x01,0x02,0x04},
    {0x40,0x40,0x40,0x40,0x40}, {0x00,0x01,0x02,0x04,0x00}, {0x20,0x54,0x54,0x54,0x78},
    {0x7F,0x48,0x44,0x44,0x38}, {0x38,0x44,0x44,0x44,0x20}, {0x38,0x44,0x44,0x48,0x7F},
    {0x38,0x54,0x54,0x54,0x18}, {0x08,0x7E,0x09,0x01,0x02}, {0x0C,0x52,0x52,0x52,0x3E},
    {0x7F,0x08,0x04,0x04,0x78}, {0x00,0x44,0x7D,0x40,0x00}, {0x20,0x40,0x44,0x3D,0x00},
    {0x7F,0x10,0x28,0x44,0x00}, {0x00,0x41,0x7F,0x40,0x00}, {0x7C,0x04,0x18,0x04,0x78},
    {0x7C,0x08,0x04,0x04,0x78}, {0x38,0x44,0x44,0x44,0x38}, {0x7C,0x14,0x14,0x14,0x08},
    {0x08,0x14,0x14,0x18,0x7C}, {0x7C,0x08,0x04,0x04,0x08}, {0x48,0x54,0x54,0x54,0x20},
    {0x04,0x3F,0x44,0x40,0x20}, {0x3C,0x40,0x40,0x20,0x7C}, {0x1C,0x20,0x40,0x20,0x1C},
    {0x3C,0x40,0x30,0x40,0x3C}, {0x44,0x28,0x10,0x28,0x44}, {0x0C,0x50,0x50,0x50,0x3C},
    {0x44,0x64,0x54,0x4C,0x44}, {0x00,0x08,0x36,0x41,0x00}, {0x00,0x00,0x7F,0x00,0x00},
    {0x00,0x41,0x36,0x08,0x00}, {0x08,0x04,0x08,0x10,0x08}
};

static int fallback_font_scale(FontId fid) {
    return (fid == FONT_GRANDE || fid == FONT_IP) ? 2 : 1;
}

static void glyph_cache_free(OLEDDisplay *d) {
    for (int i = 0; i < FONT_COUNT; i++) {
        if (!d->glyphs[i]) continue;
        for (int j = 0; j < GLYPH_CACHE_SLOTS; j++) free(d->glyphs[i][j].bitmap);
        free(d->glyphs[i]);
        d->glyphs[i] = NULL;
    }
    free(d->scratch.bitmap);
    d->scratch.bitmap = NULL;
    d->scratch.bitmap_cap = 0;
    d->scratch.used = false;
}

static GlyphEntry *glyph_get(OLEDDisplay *d, FontId fid, uint32_t cp) {
    if (!d->ft_ok || !d->faces[fid]) return NULL;

    if (!d->glyphs[fid]) {
        d->glyphs[fid] = calloc(GLYPH_CACHE_SLOTS, sizeof(GlyphEntry));
    }

    GlyphEntry *slot = NULL;
    if (d->glyphs[fid]) {
        const unsigned h = (unsigned)((cp * 2654435761u) % GLYPH_CACHE_SLOTS);
        for (unsigned i = 0; i < GLYPH_CACHE_SLOTS; i++) {
            GlyphEntry *e = &d->glyphs[fid][(h + i) % GLYPH_CACHE_SLOTS];
            if (!e->used) {
                slot = e;
                break;
            }
            if (e->codepoint == cp) return e;
        }
    }
    if (!slot) slot = &d->scratch;

    FT_Face face = d->faces[fid];
    if (FT_Load_Char(face, cp, FT_LOAD_RENDER) != 0) return NULL;
    FT_GlyphSlot g = face->glyph;
    FT_Bitmap *bm = &g->bitmap;

    const size_t need = (bm->rows > 0 && bm->pitch > 0)
                            ? (size_t)bm->rows * (size_t)bm->pitch
                            : 1;
    if (slot->bitmap_cap < need) {
        uint8_t *nb = realloc(slot->bitmap, need);
        if (!nb) return NULL;
        slot->bitmap = nb;
        slot->bitmap_cap = need;
    }
    if (bm->buffer && need > 1) {
        memcpy(slot->bitmap, bm->buffer, (size_t)bm->rows * (size_t)bm->pitch);
    } else {
        slot->bitmap[0] = 0;
    }

    slot->used = true;
    slot->codepoint = cp;
    slot->bitmap_left = g->bitmap_left;
    slot->bitmap_top = g->bitmap_top;
    slot->width = (int)bm->width;
    slot->rows = (int)bm->rows;
    slot->pitch = (int)bm->pitch;
    slot->pixel_mode = (unsigned)bm->pixel_mode;
    slot->advance_x = (long)g->advance.x;
    return slot;
}

static int oled_text_width(OLEDDisplay *d, FontId fid, const char *text) {
    if (!d->ft_ok || !d->faces[fid]) {
        int scale = fallback_font_scale(fid);
        int chars = 0;
        const char *p = text;
        while (*p) {
            utf8_next(&p);
            chars++;
        }
        return chars * 6 * scale;
    }
    int width = 0;
    const char *p = text;
    while (*p) {
        uint32_t cp = utf8_next(&p);
        GlyphEntry *gl = glyph_get(d, fid, cp);
        if (gl) width += (int)(gl->advance_x >> 6);
    }
    return width;
}

static int oled_micro_width(const char *text) {
    int chars = 0;
    const char *p = text;
    while (*p) {
        utf8_next(&p);
        chars++;
    }
    return chars > 0 ? (chars * 6 - 1) : 0;
}

static void oled_draw_micro_text(OLEDDisplay *d, int x, int y, const char *text, bool on) {
    int pen_x = x;
    const char *p = text;
    while (*p) {
        uint32_t cp = utf8_next(&p);
        if (cp == 0xB0) cp = '*';
        else if (cp == 0x25B2) cp = '^';
        else if (cp == 0x25BC) cp = 'v';
        else if (cp == 0xE1 || cp == 0xC1) cp = 'A';
        else if (cp == 0xE9 || cp == 0xC9) cp = 'E';
        else if (cp == 0xED || cp == 0xCD) cp = 'I';
        else if (cp == 0xF3 || cp == 0xD3) cp = 'O';
        else if (cp == 0xFA || cp == 0xDA) cp = 'U';
        else if (cp == 0xF1 || cp == 0xD1) cp = 'N';
        if (cp < 32 || cp > 126) cp = '?';
        const uint8_t *glyph = FONT5X7[cp - 32];
        for (int col = 0; col < 5; col++) {
            uint8_t bits = glyph[col];
            for (int row = 0; row < 7; row++) {
                if (bits & (1U << row)) {
                    oled_pixel(d, pen_x + col, y + row, on);
                }
            }
        }
        pen_x += 6;
    }
}

static void oled_draw_text_fallback(OLEDDisplay *d, FontId fid, int x, int y, const char *text, bool on) {
    int scale = fallback_font_scale(fid);
    int pen_x = x;
    const char *p = text;
    while (*p) {
        uint32_t cp = utf8_next(&p);
        if (cp < 32 || cp > 126) cp = '?';
        const uint8_t *glyph = FONT5X7[cp - 32];
        for (int col = 0; col < 5; col++) {
            uint8_t bits = glyph[col];
            for (int row = 0; row < 7; row++) {
                if (bits & (1U << row)) {
                    oled_fill_rect(d, pen_x + col * scale, y + row * scale, scale, scale, on);
                }
            }
        }
        pen_x += 6 * scale;
    }
}

static void oled_draw_text_color(OLEDDisplay *d, FontId fid, int x, int y, const char *text, bool on) {
    if (!d->ft_ok || !d->faces[fid]) {
        oled_draw_text_fallback(d, fid, x, y, text, on);
        return;
    }
    int ascender = 0;
    if (d->ft_ok && d->faces[fid]) {
        ascender = (int)(d->faces[fid]->size->metrics.ascender >> 6);
    }
    int baseline_y = y + ascender;
    int pen_x = x;
    const char *p = text;

    while (*p) {
        uint32_t cp = utf8_next(&p);
        GlyphEntry *gl = glyph_get(d, fid, cp);
        if (!gl) continue;
        int gx = pen_x + gl->bitmap_left;
        int gy = baseline_y - gl->bitmap_top;

        if (gl->pixel_mode == FT_PIXEL_MODE_GRAY) {
            for (int r = 0; r < gl->rows; r++) {
                const uint8_t *row = gl->bitmap + (size_t)r * (size_t)gl->pitch;
                for (int c = 0; c < gl->width; c++) {
                    if (row[c] >= 110) {
                        oled_pixel(d, gx + c, gy + r, on);
                    }
                }
            }
        } else if (gl->pixel_mode == FT_PIXEL_MODE_MONO) {
            for (int r = 0; r < gl->rows; r++) {
                const uint8_t *row = gl->bitmap + (size_t)r * (size_t)gl->pitch;
                for (int c = 0; c < gl->width; c++) {
                    if (row[c >> 3] & (0x80 >> (c & 7))) {
                        oled_pixel(d, gx + c, gy + r, on);
                    }
                }
            }
        }
        pen_x += (int)(gl->advance_x >> 6);
    }
}

static void oled_draw_text(OLEDDisplay *d, FontId fid, int x, int y, const char *text) {
    oled_draw_text_color(d, fid, x, y, text, true);
}

static void oled_truncate(OLEDDisplay *d, FontId fid, const char *src, char *dst, size_t dst_sz, int max_w) {
    snprintf(dst, dst_sz, "%s", src);
    if (oled_text_width(d, fid, dst) <= max_w) return;

    size_t len = strlen(dst);
    while (len > 0) {
        do {
            len--;
        } while (len > 0 && ((unsigned char)dst[len] & 0xC0) == 0x80);
        dst[len] = '\0';
        char tmp[MAX_STR_LEN + 4];
        snprintf(tmp, sizeof(tmp), "%.250s...", dst);
        if (oled_text_width(d, fid, tmp) <= max_w) {
            snprintf(dst, dst_sz, "%.255s", tmp);
            return;
        }
    }
    dst[0] = '\0';
}

static void oled_flush(OLEDDisplay *d, bool force) {
    if (d->i2c_fd < 0) return;
    if (d->width <= 0 || d->width > OLED_MAX_WIDTH || d->pages <= 0) return;

    const size_t fb_len = (size_t)d->width * (size_t)d->pages;
    if (!force && d->has_last_fb && memcmp(d->fb, d->last_fb, fb_len) == 0) {
        return;
    }
    const uint8_t addr_cmds[] = {
        0x21, 0x00, (uint8_t)(d->width - 1),
        0x22, 0x00, (uint8_t)(d->pages - 1)
    };
    if (ssd1306_cmds(d->i2c_fd, addr_cmds, sizeof(addr_cmds)) < 0) return;

    uint8_t pkt[OLED_MAX_WIDTH + 1];
    pkt[0] = 0x40;
    for (int page = 0; page < d->pages; page++) {
        memcpy(pkt + 1, d->fb + (size_t)page * (size_t)d->width, (size_t)d->width);
        if (write(d->i2c_fd, pkt, (size_t)d->width + 1) != (ssize_t)(size_t)d->width + 1) {
            return;
        }
    }
    memcpy(d->last_fb, d->fb, fb_len);
    d->has_last_fb = true;
}

static void oled_init(OLEDDisplay *d, const AppConfig *cfg) {
    memset(d, 0, sizeof(*d));
    d->i2c_fd = -1;
    d->width = cfg->oled_width;
    d->height = cfg->oled_height;
    d->pages = cfg->oled_height / 8;

    char dev[32];
    snprintf(dev, sizeof(dev), "/dev/i2c-%d", cfg->oled_bus);
    d->i2c_fd = open(dev, O_RDWR);
    if (d->i2c_fd < 0) {
        log_msg("WARN: no se pudo abrir %s: %s%s (modo sin OLED)", dev, strerror(errno),
                errno == EACCES ? " [revisa grupo 'i2c']" : "");
    } else if (ioctl(d->i2c_fd, I2C_SLAVE, cfg->oled_addr) < 0) {
        log_msg("WARN: ioctl I2C_SLAVE 0x%02X falló: %s", cfg->oled_addr, strerror(errno));
        close(d->i2c_fd);
        d->i2c_fd = -1;
    } else {
        const uint8_t mux_ratio = (uint8_t)(d->height - 1);
        const uint8_t com_pins = (d->height == 32) ? 0x02 : 0x12;
        const uint8_t init_seq[] = {
            0xAE, 0xD5, 0x80, 0xA8, mux_ratio, 0xD3, 0x00, 0x40,
            0x8D, 0x14, 0x20, 0x00, 0xA1, 0xC8, 0xDA, com_pins,
            0x81, 0xCF, 0xD9, 0xF1, 0xDB, 0x40, 0xA4, 0xA6,
            0x2E, 0xAF
        };
        if (ssd1306_cmds(d->i2c_fd, init_seq, sizeof(init_seq)) < 0) {
            log_msg("ERROR inicializando OLED SSD1306");
            close(d->i2c_fd);
            d->i2c_fd = -1;
        } else {
            oled_clear_fb(d);
            oled_flush(d, true);
            log_msg("OLED SSD1306 inicializado en 0x%02X (%s)", cfg->oled_addr, dev);
        }
    }

    if (FT_Init_FreeType(&d->ft) == 0) {
        const char *normal_candidates[] = {
            "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
            "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
            "/usr/share/fonts/truetype/freefont/FreeSans.ttf",
            NULL
        };
        const char *bold_candidates[] = {
            "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
            "/usr/share/fonts/truetype/liberation/LiberationSans-Bold.ttf",
            "/usr/share/fonts/truetype/freefont/FreeSansBold.ttf",
            NULL
        };
        const char *normal_ttf = NULL;
        const char *bold_ttf = NULL;
        for (int i = 0; normal_candidates[i]; i++) {
            if (access(normal_candidates[i], R_OK) == 0) {
                normal_ttf = normal_candidates[i];
                break;
            }
        }
        for (int i = 0; bold_candidates[i]; i++) {
            if (access(bold_candidates[i], R_OK) == 0) {
                bold_ttf = bold_candidates[i];
                break;
            }
        }
        if (!bold_ttf) bold_ttf = normal_ttf;

        struct { FontId id; const char *path; FT_UInt px; } specs[FONT_COUNT] = {
            {FONT_NORMAL, normal_ttf, 11},
            {FONT_BOLD, bold_ttf, 12},
            {FONT_MEDIA, normal_ttf, 15},
            {FONT_IP, bold_ttf, 16},
            {FONT_GRANDE, bold_ttf, 24},
            {FONT_BOLD_MEDIA, bold_ttf, 15},
        };
        d->ft_ok = (normal_ttf != NULL || bold_ttf != NULL);
        if (!d->ft_ok) {
            log_msg("WARN: fuentes TrueType no encontradas; usando fuente bitmap integrada 5x7");
            FT_Done_FreeType(d->ft);
            d->ft = NULL;
        } else {
            for (int i = 0; i < FONT_COUNT; i++) {
                if (specs[i].path && FT_New_Face(d->ft, specs[i].path, 0, &d->faces[specs[i].id]) == 0) {
                    FT_Set_Pixel_Sizes(d->faces[specs[i].id], 0, specs[i].px);
                } else {
                    d->faces[specs[i].id] = NULL;
                }
            }
        }
    } else {
        log_msg("WARN: FreeType2 no inicializó; usando fuente bitmap integrada 5x7");
    }
}

static void oled_shutdown(OLEDDisplay *d) {
    if (d->i2c_fd >= 0) {
        oled_clear_fb(d);
        oled_flush(d, true);
        ssd1306_cmd(d->i2c_fd, 0xAE);
        close(d->i2c_fd);
        d->i2c_fd = -1;
    }
    if (d->ft_ok) {
        for (int i = 0; i < FONT_COUNT; i++) {
            if (d->faces[i]) FT_Done_Face(d->faces[i]);
        }
        FT_Done_FreeType(d->ft);
        d->ft_ok = false;
    }
    glyph_cache_free(d);
}

static void oled_wake(OLEDDisplay *d) {
    /* Enciende el panel (0xAF) sin cerrar el fd I2C. Se usa para salir del
       estado de apagado por inactividad (idle-off). */
    if (d->i2c_fd < 0) return;
    ssd1306_cmd(d->i2c_fd, 0xAF);
}

static void oled_draw_icon(OLEDDisplay *d, const char *tipo, int cx, int cy, int size) {
    int h = size / 2;
    if (strcmp(tipo, "play") == 0) {
        oled_fill_triangle(d, cx - h + 2, cy - h, cx - h + 2, cy + h, cx + h, cy);
    } else if (strcmp(tipo, "pausa") == 0) {
        int w = (size / 4 > 3) ? (size / 4) : 3;
        oled_fill_rect(d, cx - h + 1, cy - h, w, size + 1, true);
        oled_fill_rect(d, cx + h - w, cy - h, w, size + 1, true);
    } else if (strcmp(tipo, "siguiente") == 0) {
        oled_fill_triangle(d, cx - h, cy - h + 1, cx - h, cy + h - 1, cx, cy);
        oled_fill_triangle(d, cx, cy - h + 1, cx, cy + h - 1, cx + h, cy);
    } else if (strcmp(tipo, "anterior") == 0) {
        oled_fill_triangle(d, cx, cy - h + 1, cx, cy + h - 1, cx - h, cy);
        oled_fill_triangle(d, cx + h, cy - h + 1, cx + h, cy + h - 1, cx, cy);
    } else if (strcmp(tipo, "menu") == 0) {
        for (int dy = -4; dy <= 4; dy += 4) {
            oled_fill_rect(d, cx - h, cy + dy - 1, size + 1, 3, true);
        }
    } else if (strcmp(tipo, "volumen") == 0) {
        oled_fill_rect(d, cx - h, cy - 3, h - 1, 7, true);
        oled_fill_triangle(d, cx - 2, cy - 3, cx + 3, cy - h, cx + 3, cy + h);
        oled_fill_triangle(d, cx - 2, cy - 3, cx + 3, cy + h, cx - 2, cy + 3);
        oled_draw_arc(d, cx + 2, cy, 5, -55.0, 55.0);
        oled_draw_arc(d, cx + 2, cy, 9, -55.0, 55.0);
    } else if (strcmp(tipo, "cargando") == 0) {
        oled_draw_arc(d, cx, cy, h, 30.0, 310.0);
        oled_fill_triangle(d, cx + h - 3, cy - 3, cx + h + 2, cy - 1, cx + h - 1, cy + 3);
    } else if (strcmp(tipo, "opcion") == 0) {
        oled_fill_triangle(d, cx, cy - h, cx + h, cy, cx - h, cy);
        oled_fill_triangle(d, cx, cy + h, cx + h, cy, cx - h, cy);
    } else if (strcmp(tipo, "stop") == 0) {
        oled_fill_rect(d, cx - h + 2, cy - h + 2, size - 3, size - 3, true);
    }
}

static void oled_show_override(OLEDDisplay *d, const char *tipo, const char *texto, double duracion, bool persistente) {
    d->override_until = persistente ? 1e18 : (now_sec() + duracion);
    if (d->i2c_fd < 0) return;

    oled_clear_fb(d);
    oled_draw_round_rect(d, 4, 3, d->width - 8, d->height - 6, 3);
    oled_draw_icon(d, tipo, d->width / 2, 21, 16);

    FontId fid = FONT_BOLD_MEDIA;
    if (oled_text_width(d, fid, texto) > d->width - 18) fid = FONT_BOLD;
    if (oled_text_width(d, fid, texto) > d->width - 18) fid = FONT_NORMAL;

    char fit[MAX_STR_LEN];
    oled_truncate(d, fid, texto, fit, sizeof(fit), d->width - 16);
    int w = oled_text_width(d, fid, fit);
    int x = (d->width - w) / 2;
    if (x < 8) x = 8;
    oled_draw_text(d, fid, x, 37, fit);
    oled_flush(d, false);
}

static void oled_header_modern(OLEDDisplay *d, const char *titulo, int page_idx, int total_pages, bool playing) {
    char fit[64];
    int max_tag_w = (total_pages > 0) ? 74 : (d->width - 14);
    oled_truncate(d, FONT_NORMAL, titulo, fit, sizeof(fit), max_tag_w);
    int tw = oled_text_width(d, FONT_NORMAL, fit);
    int pill_w = tw + 8;
    if (pill_w < 24) pill_w = 24;
    oled_draw_text_color(d, FONT_NORMAL, 6, 1, fit, true);

    if (playing) {
        oled_draw_icon(d, "play", 86, 6, 6);
    }

    if (total_pages > 0) {
        int start_x = d->width - total_pages * 5 - 2;
        for (int i = 0; i < total_pages; i++) {
            int cx = start_x + i * 5;
            if (i == page_idx) {
                oled_fill_round_rect(d, cx, 5, 4, 4, 1, true);
            } else {
                oled_fill_rect(d, cx + 1, 6, 2, 2, true);
            }
        }
    }
    oled_dotted_hline(d, 2, d->width - 3, 14);
}

static void oled_progress_bar(OLEDDisplay *d, int x, int y, int w, int h, double pct) {
    if (pct < 0.0) pct = 0.0;
    if (pct > 100.0) pct = 100.0;
    oled_draw_round_rect(d, x, y, w, h, 2);
    int inner_max = w - 4;
    if (inner_max < 1) return;
    int fill = (int)lround((double)inner_max * pct / 100.0);
    if (fill > 0) {
        oled_fill_rect(d, x + 2, y + 2, fill, h - 4, true);
    }
}

static void oled_show_menu(OLEDDisplay *d, const AppConfig *cfg, int selected_idx) {
    d->override_until = 1e18;
    if (d->i2c_fd < 0) return;

    oled_clear_fb(d);
    oled_header_modern(d, "MENÚ", -1, 0, false);

    char count_txt[16];
    snprintf(count_txt, sizeof(count_txt), "%d/%d", selected_idx + 1, cfg->menu_count);
    int cw = oled_micro_width(count_txt);
    oled_draw_micro_text(d, d->width - cw - 3, 4, count_txt, true);

    int visible = (cfg->menu_count < 3) ? cfg->menu_count : 3;
    int start = 0;
    if (cfg->menu_count > 3) {
        start = selected_idx - 1;
        if (start < 0) start = 0;
        if (start > cfg->menu_count - 3) start = cfg->menu_count - 3;
    }

    for (int row = 0; row < visible; row++) {
        int idx = start + row;
        int y = 16 + row * 12;
        bool active = (idx == selected_idx);
        char label[72], fit[72];
        snprintf(label, sizeof(label), "%s%s", active ? "> " : "  ", cfg->menu_options[idx]);
        oled_truncate(d, FONT_NORMAL, label, fit, sizeof(fit), d->width - 10);

        if (active) {
            oled_fill_round_rect(d, 2, y, d->width - 4, 12, 2, true);
            oled_draw_text_color(d, FONT_NORMAL, 6, y, fit, false);
        } else {
            oled_draw_text_color(d, FONT_NORMAL, 6, y, fit, true);
        }
    }

    oled_dotted_hline(d, 2, d->width - 3, 53);
    const char *hint = "B:-  N:OK  R:+";
    int hw = oled_micro_width(hint);
    oled_draw_micro_text(d, (d->width - hw) / 2, 56, hint, true);
    oled_flush(d, false);
}

static void oled_show_volume(OLEDDisplay *d, int vol) {
    d->override_until = 1e18;
    if (d->i2c_fd < 0) return;

    oled_clear_fb(d);
    oled_header_modern(d, "VOLUMEN", -1, 0, false);
    oled_draw_icon(d, "volumen", d->width - 12, 6, 8);

    char txt[24];
    if (vol < 0) snprintf(txt, sizeof(txt), "N/D");
    else snprintf(txt, sizeof(txt), "%d%%", vol);

    int w = oled_text_width(d, FONT_GRANDE, txt);
    oled_draw_text(d, FONT_GRANDE, (d->width - w) / 2, 16, txt);

    oled_progress_bar(d, 6, 42, d->width - 12, 8, (vol < 0) ? 0.0 : (double)vol);
    oled_dotted_hline(d, 2, d->width - 3, 53);
    const char *hint = "B:-5  N:SALIR  R:+5";
    int hw = oled_micro_width(hint);
    oled_draw_micro_text(d, (d->width - hw) / 2, 56, hint, true);
    oled_flush(d, false);
}

static void oled_draw_bars(OLEDDisplay *d, const int *bars, int num_bars, int ascii_max) {
    if (d->i2c_fd < 0) return;
    oled_clear_fb(d);
    if (num_bars < 1) num_bars = 1;
    if (num_bars > MAX_BARS) num_bars = MAX_BARS;
    if (ascii_max < 1) ascii_max = 62;

    double now = now_sec();
    double dt = (d->peak_last_ts > 0.0) ? (now - d->peak_last_ts) : 0.04;
    if (dt < 0.0) dt = 0.0;
    if (dt > 0.2) dt = 0.2;
    d->peak_last_ts = now;

    int gap = 2;
    int bar_w = (d->width - 10 - (num_bars - 1) * gap) / num_bars;
    if (bar_w < 2) bar_w = 2;
    int total_w = num_bars * bar_w + (num_bars - 1) * gap;
    int x_start = (d->width - total_w) / 2;
    if (x_start < 0) x_start = 0;

    int max_h = d->height - 3;
    for (int i = 0; i < num_bars; i++) {
        int x = x_start + i * (bar_w + gap);
        int h = (int)lround((double)bars[i] * (double)max_h / (double)ascii_max);
        if (h < 0) h = 0;
        if (h > max_h) h = max_h;

        /* Barras segmentadas estilo LED (3px encendido + 1px espacio) */
        for (int sy = 0; sy < h; sy += 4) {
            int seg_h = (h - sy >= 3) ? 3 : (h - sy);
            oled_fill_rect(d, x, d->height - 1 - sy - seg_h, bar_w, seg_h, true);
        }

        /* Indicador de pico con caída suave */
        if ((double)h >= d->peak_bars[i]) {
            d->peak_bars[i] = (double)h;
        } else {
            d->peak_bars[i] -= 26.0 * dt;
            if (d->peak_bars[i] < (double)h) d->peak_bars[i] = (double)h;
        }
        int ph = (int)lround(d->peak_bars[i]);
        if (ph >= 2) {
            int cap_y = d->height - 1 - ph - 1;
            if (cap_y < 0) cap_y = 0;
            oled_fill_rect(d, x, cap_y, bar_w, 2, true);
        }
    }
    oled_flush(d, false);
}

/* ------------------------------------------------------------------------- */
/* MPD (cliente TCP directo)                                                 */
/* ------------------------------------------------------------------------- */
typedef struct {
    char host[128];
    int port;
    char hcjb_url[MAX_STR_LEN];
    char favorite_artist[128];
    char library_path[128];
    double cache_ttl;

    pthread_mutex_t lock;
    double cache_ts;
    char cached_title[MAX_STR_LEN];
    char cached_artist[MAX_STR_LEN];
    char cached_icon[16];
    int cached_volume;
    bool cached_playing;
} MPDController;

static void mpd_init(MPDController *m, const AppConfig *cfg) {
    memset(m, 0, sizeof(*m));
    snprintf(m->host, sizeof(m->host), "%s", cfg->mpd_host);
    m->port = cfg->mpd_port;
    snprintf(m->hcjb_url, sizeof(m->hcjb_url), "%s", cfg->mpd_hcjb_url);
    snprintf(m->favorite_artist, sizeof(m->favorite_artist), "%s", cfg->mpd_favorite_artist);
    snprintf(m->library_path, sizeof(m->library_path), "%s", cfg->mpd_library_path);
    m->cache_ttl = cfg->ui_ttl_mpd;
    snprintf(m->cached_icon, sizeof(m->cached_icon), "stop");
    m->cached_volume = -1;
    pthread_mutex_init(&m->lock, NULL);
}

static void mpd_quote(const char *src, char *dst, size_t dst_sz) {
    size_t j = 0;
    if (j + 1 < dst_sz) dst[j++] = '"';
    for (size_t i = 0; src[i] && j + 3 < dst_sz; i++) {
        if (src[i] == '"' || src[i] == '\\') dst[j++] = '\\';
        dst[j++] = src[i];
    }
    if (j + 1 < dst_sz) dst[j++] = '"';
    dst[j] = '\0';
}

static int mpd_connect_sock(const char *host, int port) {
    struct addrinfo hints, *res = NULL, *rp;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%d", port);

    if (getaddrinfo(host, port_str, &hints, &res) != 0) return -1;

    int fd = -1;
    for (rp = res; rp != NULL; rp = rp->ai_next) {
        fd = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (fd < 0) continue;
        struct timeval tv = {.tv_sec = 3, .tv_usec = 0};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        if (connect(fd, rp->ai_addr, rp->ai_addrlen) == 0) break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    return fd;
}

typedef struct {
    char state[16];
    int volume;
    bool has_volume;
    char artist[MAX_STR_LEN];
    char title[MAX_STR_LEN];
    char name[MAX_STR_LEN];
    char file[MAX_PATH_LEN];
} MPDResponse;

static bool mpd_send_cmds(MPDController *m, const char **cmds, int ncmds, MPDResponse *out) {
    if (out) {
        memset(out, 0, sizeof(*out));
        out->volume = -1;
    }
    pthread_mutex_lock(&m->lock);

    int fd = mpd_connect_sock(m->host, m->port);
    if (fd < 0) {
        pthread_mutex_unlock(&m->lock);
        return false;
    }

    FILE *fp = fdopen(fd, "r+");
    if (!fp) {
        close(fd);
        pthread_mutex_unlock(&m->lock);
        return false;
    }

    char line[1024];
    bool ok = false;
    if (fgets(line, sizeof(line), fp) && strncmp(line, "OK", 2) == 0) {
        if (ncmds > 1) {
            fprintf(fp, "command_list_begin\n");
            for (int i = 0; i < ncmds; i++) fprintf(fp, "%s\n", cmds[i]);
            fprintf(fp, "command_list_end\n");
        } else {
            fprintf(fp, "%s\n", cmds[0]);
        }
        fflush(fp);

        while (fgets(line, sizeof(line), fp)) {
            size_t l = strlen(line);
            while (l > 0 && (line[l - 1] == '\n' || line[l - 1] == '\r')) line[--l] = '\0';
            if (strcmp(line, "OK") == 0) {
                ok = true;
                break;
            }
            if (strncmp(line, "ACK", 3) == 0) {
                log_msg("MPD ACK: %s", line);
                break;
            }
            if (!out) continue;
            char *sep = strstr(line, ": ");
            if (!sep) continue;
            *sep = '\0';
            const char *k = line;
            const char *v = sep + 2;
            if (strcmp(k, "state") == 0) snprintf(out->state, sizeof(out->state), "%s", v);
            else if (strcmp(k, "volume") == 0) {
                out->volume = atoi(v);
                out->has_volume = true;
            } else if (strcmp(k, "Artist") == 0) snprintf(out->artist, sizeof(out->artist), "%s", v);
            else if (strcmp(k, "Title") == 0) snprintf(out->title, sizeof(out->title), "%s", v);
            else if (strcmp(k, "Name") == 0) snprintf(out->name, sizeof(out->name), "%s", v);
            else if (strcmp(k, "file") == 0) snprintf(out->file, sizeof(out->file), "%s", v);
        }
        fprintf(fp, "close\n");
        fflush(fp);
    }

    fclose(fp);
    pthread_mutex_unlock(&m->lock);
    return ok;
}

static void mpd_invalidate(MPDController *m) {
    pthread_mutex_lock(&m->lock);
    m->cache_ts = 0.0;
    pthread_mutex_unlock(&m->lock);
}

static bool mpd_get_state(MPDController *m, bool force, char *title, size_t tsz,
                          char *artist, size_t asz, char *icon, size_t isz) {
    double now = now_sec();
    pthread_mutex_lock(&m->lock);
    if (!force && (now - m->cache_ts) < m->cache_ttl) {
        if (title) snprintf(title, tsz, "%s", m->cached_title);
        if (artist) snprintf(artist, asz, "%s", m->cached_artist);
        if (icon) snprintf(icon, isz, "%s", m->cached_icon);
        bool playing = m->cached_playing;
        pthread_mutex_unlock(&m->lock);
        return playing;
    }
    pthread_mutex_unlock(&m->lock);

    const char *cmds[2] = {"status", "currentsong"};
    MPDResponse resp;
    bool ok = mpd_send_cmds(m, cmds, 2, &resp);

    char out_title[MAX_STR_LEN] = "";
    char out_artist[MAX_STR_LEN] = "";
    char out_icon[16] = "stop";
    bool playing = false;

    if (ok && (strcmp(resp.state, "play") == 0 || strcmp(resp.state, "pause") == 0)) {
        if (strcmp(resp.state, "play") == 0) {
            snprintf(out_icon, sizeof(out_icon), "play");
            playing = true;
        } else {
            snprintf(out_icon, sizeof(out_icon), "pausa");
        }
        snprintf(out_artist, sizeof(out_artist), "%s", resp.artist[0] ? resp.artist : resp.name);
        if (resp.title[0]) {
            snprintf(out_title, sizeof(out_title), "%s", resp.title);
        } else if (resp.file[0]) {
            if (strncmp(resp.file, "http://", 7) == 0 || strncmp(resp.file, "https://", 8) == 0) {
                snprintf(out_title, sizeof(out_title), "%.255s", resp.name[0] ? resp.name : resp.file);
            } else {
                const char *base = strrchr(resp.file, '/');
                base = base ? base + 1 : resp.file;
                snprintf(out_title, sizeof(out_title), "%.255s", base);
                char *dot = strrchr(out_title, '.');
                if (dot) *dot = '\0';
            }
        }
    }

    int out_vol = (ok && resp.has_volume) ? resp.volume : -1;

    pthread_mutex_lock(&m->lock);
    m->cache_ts = now;
    snprintf(m->cached_title, sizeof(m->cached_title), "%s", out_title);
    snprintf(m->cached_artist, sizeof(m->cached_artist), "%s", out_artist);
    snprintf(m->cached_icon, sizeof(m->cached_icon), "%s", out_icon);
    if (ok && resp.has_volume) m->cached_volume = out_vol;
    m->cached_playing = playing;
    pthread_mutex_unlock(&m->lock);

    if (title) snprintf(title, tsz, "%s", out_title);
    if (artist) snprintf(artist, asz, "%s", out_artist);
    if (icon) snprintf(icon, isz, "%s", out_icon);
    return playing;
}

static int mpd_get_cached_volume(MPDController *m) {
    pthread_mutex_lock(&m->lock);
    int v = m->cached_volume;
    pthread_mutex_unlock(&m->lock);
    return v;
}

static bool mpd_is_playing(MPDController *m, bool force) {
    return mpd_get_state(m, force, NULL, 0, NULL, 0, NULL, 0);
}

static bool mpd_toggle(MPDController *m) {
    const char *st_cmd[1] = {"status"};
    MPDResponse resp;
    if (!mpd_send_cmds(m, st_cmd, 1, &resp)) return false;

    bool playing = false;
    if (strcmp(resp.state, "play") == 0) {
        const char *c[1] = {"pause 1"};
        mpd_send_cmds(m, c, 1, NULL);
        playing = false;
    } else if (strcmp(resp.state, "pause") == 0) {
        const char *c[1] = {"pause 0"};
        mpd_send_cmds(m, c, 1, NULL);
        playing = true;
    } else {
        const char *c[1] = {"play"};
        mpd_send_cmds(m, c, 1, NULL);
        if (mpd_send_cmds(m, st_cmd, 1, &resp)) {
            playing = (strcmp(resp.state, "play") == 0);
        }
    }
    mpd_invalidate(m);
    return playing;
}

static void mpd_simple_cmd(MPDController *m, const char *cmd) {
    const char *c[1] = {cmd};
    mpd_send_cmds(m, c, 1, NULL);
    mpd_invalidate(m);
}

static int mpd_get_current_volume(MPDController *m) {
    const char *st_cmd[1] = {"status"};
    MPDResponse resp;
    if (!mpd_send_cmds(m, st_cmd, 1, &resp) || !resp.has_volume || resp.volume < 0) {
        return -1;
    }
    pthread_mutex_lock(&m->lock);
    m->cached_volume = resp.volume;
    pthread_mutex_unlock(&m->lock);
    return resp.volume;
}

static int mpd_volume_delta(MPDController *m, int delta) {
    int cur = mpd_get_current_volume(m);
    if (cur < 0) return -1;
    int nv = cur + delta;
    if (nv < 0) nv = 0;
    if (nv > 100) nv = 100;
    char cmd[32];
    snprintf(cmd, sizeof(cmd), "setvol %d", nv);
    const char *c[1] = {cmd};
    mpd_send_cmds(m, c, 1, NULL);
    pthread_mutex_lock(&m->lock);
    m->cached_volume = nv;
    pthread_mutex_unlock(&m->lock);
    return nv;
}

static void mpd_clear_add_url(MPDController *m, const char *url) {
    char q[MAX_STR_LEN + 32], add_cmd[MAX_STR_LEN + 48];
    mpd_quote(url, q, sizeof(q));
    snprintf(add_cmd, sizeof(add_cmd), "add %s", q);
    const char *cmds[3] = {"clear", add_cmd, "play"};
    mpd_send_cmds(m, cmds, 3, NULL);
    mpd_invalidate(m);
}

static void mpd_findadd_artist(MPDController *m, const char *artist) {
    char q[160], cmd[192];
    mpd_quote(artist, q, sizeof(q));
    snprintf(cmd, sizeof(cmd), "findadd artist %s", q);
    const char *cmds[4] = {"clear", cmd, "random 1", "play"};
    mpd_send_cmds(m, cmds, 4, NULL);
    mpd_invalidate(m);
}

static void mpd_add_random_library(MPDController *m) {
    char q[160], cmd[192];
    mpd_quote(m->library_path, q, sizeof(q));
    snprintf(cmd, sizeof(cmd), "add %s", q);
    const char *cmds[4] = {"clear", cmd, "random 1", "play"};
    mpd_send_cmds(m, cmds, 4, NULL);
    mpd_invalidate(m);
}

/* ------------------------------------------------------------------------- */
/* CAVA (visualizador on-demand)                                             */
/* ------------------------------------------------------------------------- */
typedef struct {
    char config_path[MAX_PATH_LEN];
    int num_bars;
    int latest_bars[MAX_BARS];
    pid_t pid;
    int pipe_fd;
    char fifo_path[MAX_PATH_LEN];
    atomic_bool running;
    bool available;
    double last_start_ts;
    double retry_after;
    int fail_streak;
    pthread_t thread;
    bool thread_started;
    pthread_mutex_t lock;
} CAVAManager;

static void cava_init(CAVAManager *c, const AppConfig *cfg) {
    memset(c, 0, sizeof(*c));
    atomic_init(&c->running, false);
    snprintf(c->config_path, sizeof(c->config_path), "%s", cfg->cava_config);
    snprintf(c->fifo_path, sizeof(c->fifo_path), "%s", cfg->cava_fifo);
    c->num_bars = cfg->cava_num_bars;
    c->pid = -1;
    c->pipe_fd = -1;
    pthread_mutex_init(&c->lock, NULL);

    bool has_bin = binary_exists("cava");
    bool has_cfg = (access(c->config_path, R_OK) == 0);
    c->available = has_bin && has_cfg;
    if (!has_bin) {
        log_msg("WARN: binario 'cava' no encontrado en PATH; visualizador deshabilitado");
    } else if (!has_cfg) {
        log_msg("WARN: config CAVA no encontrada en '%s'; visualizador deshabilitado", c->config_path);
    } else if (access(c->fifo_path, F_OK) != 0) {
        log_msg("WARN: FIFO '%s' no existe; el visualizador se verá a cero hasta que MPD lo cree",
                c->fifo_path);
    }
}

static void *cava_reader_thread(void *arg) {
    CAVAManager *c = (CAVAManager *)arg;
    FILE *fp = fdopen(c->pipe_fd, "r");
    if (!fp) return NULL;

    char line[1024];
    int parsed[MAX_BARS];
    while (atomic_load(&c->running) && fgets(line, sizeof(line), fp)) {
        int count = 0;
        char *p = line;
        while (*p && count < c->num_bars) {
            while (*p && (*p == ' ' || *p == ';' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
            if (!*p) break;
            char *end = NULL;
            long val = strtol(p, &end, 10);
            if (end == p) break;
            parsed[count++] = (int)val;
            p = end;
        }
        if (count == c->num_bars) {
            pthread_mutex_lock(&c->lock);
            memcpy(c->latest_bars, parsed, (size_t)c->num_bars * sizeof(int));
            pthread_mutex_unlock(&c->lock);
        }
    }
    fclose(fp);
    return NULL;
}

static void cava_start(CAVAManager *c) {
    if (!c->available || atomic_load(&c->running)) return;
    double now = now_sec();
    if (now < c->retry_after) return;

    pthread_mutex_lock(&c->lock);
    memset(c->latest_bars, 0, sizeof(c->latest_bars));
    pthread_mutex_unlock(&c->lock);

    int fds[2];
    if (pipe(fds) < 0) {
        log_msg("ERROR pipe CAVA: %s", strerror(errno));
        return;
    }

    pid_t pid = fork();
    if (pid < 0) {
        close(fds[0]);
        close(fds[1]);
        log_msg("ERROR fork CAVA: %s", strerror(errno));
        return;
    }

    if (pid == 0) {
        dup2(fds[1], STDOUT_FILENO);
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        close(fds[0]);
        close(fds[1]);
        char *argv[] = {"cava", "-p", c->config_path, NULL};
        execvp("cava", argv);
        _exit(127);
    }

    close(fds[1]);
    c->pid = pid;
    c->pipe_fd = fds[0];
    atomic_store(&c->running, true);
    c->last_start_ts = now;
    if (pthread_create(&c->thread, NULL, cava_reader_thread, c) == 0) {
        c->thread_started = true;
    } else {
        atomic_store(&c->running, false);
        close(c->pipe_fd);
        c->pipe_fd = -1;
        kill(c->pid, SIGTERM);
        waitpid(c->pid, NULL, 0);
        c->pid = -1;
    }
}

static void cava_stop(CAVAManager *c) {
    if (!atomic_load(&c->running) && c->pid < 0) return;
    atomic_store(&c->running, false);
    if (c->pid > 0) {
        kill(c->pid, SIGTERM);
        for (int i = 0; i < 30; i++) {
            int st = 0;
            if (waitpid(c->pid, &st, WNOHANG) > 0) {
                c->pid = -1;
                break;
            }
            sleep_sec(0.05);
        }
        if (c->pid > 0) {
            kill(c->pid, SIGKILL);
            waitpid(c->pid, NULL, 0);
            c->pid = -1;
        }
    }
    if (c->thread_started) {
        pthread_join(c->thread, NULL);
        c->thread_started = false;
    } else if (c->pipe_fd >= 0) {
        close(c->pipe_fd);
    }
    c->pipe_fd = -1;
    pthread_mutex_lock(&c->lock);
    memset(c->latest_bars, 0, sizeof(c->latest_bars));
    pthread_mutex_unlock(&c->lock);
}

static bool cava_is_dead(CAVAManager *c) {
    if (c->pid <= 0) return false;
    int st = 0;
    pid_t r = waitpid(c->pid, &st, WNOHANG);
    if (r > 0) {
        c->pid = -1;
        double lived = now_sec() - c->last_start_ts;
        if (lived < 2.0) {
            c->fail_streak++;
            double backoff = (c->fail_streak >= 3) ? 30.0 : 5.0;
            c->retry_after = now_sec() + backoff;
            if (c->fail_streak == 1 || c->fail_streak == 3) {
                log_msg("WARN: CAVA terminó prematuramente; reintento en %.0fs", backoff);
            }
        } else {
            c->fail_streak = 0;
            c->retry_after = 0.0;
        }
        return true;
    }
    return false;
}

static void cava_snapshot(CAVAManager *c, int *out_bars) {
    pthread_mutex_lock(&c->lock);
    memcpy(out_bars, c->latest_bars, (size_t)c->num_bars * sizeof(int));
    pthread_mutex_unlock(&c->lock);
}

/* ------------------------------------------------------------------------- */
/* Reproductor de sonidos TTS (cola secuencial con mpg123)                    */
/* ------------------------------------------------------------------------- */
typedef struct {
    char clips[SOUND_MAX_CLIPS][64];
    int count;
    bool pause_mpd;
} SoundItem;

typedef struct {
    char sounds_dir[MAX_PATH_LEN];
    char mpg123_bin[128];
    MPDController *mpd;

    SoundItem queue[SOUND_QUEUE_CAP];
    int q_head;
    int q_tail;
    int q_len;

    atomic_bool stop;
    bool has_mpg123;
    pthread_mutex_t lock;
    pthread_cond_t cond;
    pthread_t thread;
} SoundPlayer;

static bool sound_file_exists(SoundPlayer *sp, const char *name, char *path_out, size_t sz) {
    snprintf(path_out, sz, "%s/%s.mp3", sp->sounds_dir, name);
    return access(path_out, R_OK) == 0;
}

static void sound_play_clip(SoundPlayer *sp, const char *name) {
    if (!sp->has_mpg123) return;
    char path[MAX_PATH_LEN + 80];
    if (!sound_file_exists(sp, name, path, sizeof(path))) return;

    pid_t pid = fork();
    if (pid < 0) return;
    if (pid == 0) {
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        char *argv[] = {sp->mpg123_bin, "-q", path, NULL};
        execvp(sp->mpg123_bin, argv);
        _exit(127);
    }
    int st = 0;
    waitpid(pid, &st, 0);
}

static void mpd_resume_if_paused(MPDController *m) {
    const char *st_cmd[1] = {"status"};
    MPDResponse resp;
    if (mpd_send_cmds(m, st_cmd, 1, &resp) && strcmp(resp.state, "pause") == 0) {
        const char *c[1] = {"pause 0"};
        mpd_send_cmds(m, c, 1, NULL);
        mpd_invalidate(m);
    }
}

static void *sound_worker(void *arg) {
    SoundPlayer *sp = (SoundPlayer *)arg;
    bool paused_by_me = false;

    while (1) {
        pthread_mutex_lock(&sp->lock);
        while (sp->q_len == 0 && !atomic_load(&sp->stop)) {
            pthread_cond_wait(&sp->cond, &sp->lock);
        }
        if (atomic_load(&sp->stop)) {
            pthread_mutex_unlock(&sp->lock);
            break;
        }
        SoundItem item = sp->queue[sp->q_head];
        sp->q_head = (sp->q_head + 1) % SOUND_QUEUE_CAP;
        sp->q_len--;
        pthread_mutex_unlock(&sp->lock);

        if (item.pause_mpd && !paused_by_me) {
            if (mpd_is_playing(sp->mpd, true)) {
                mpd_simple_cmd(sp->mpd, "pause 1");
                paused_by_me = true;
                sleep_sec(0.25);
            }
        }

        for (int i = 0; i < item.count && !atomic_load(&sp->stop); i++) {
            sound_play_clip(sp, item.clips[i]);
        }

        pthread_mutex_lock(&sp->lock);
        bool empty_now = (sp->q_len == 0);
        pthread_mutex_unlock(&sp->lock);
        if (paused_by_me && empty_now && !atomic_load(&sp->stop)) {
            mpd_resume_if_paused(sp->mpd);
            paused_by_me = false;
        }
    }

    if (paused_by_me) mpd_resume_if_paused(sp->mpd);
    return NULL;
}

static void sound_init(SoundPlayer *sp, const AppConfig *cfg, MPDController *mpd) {
    memset(sp, 0, sizeof(*sp));
    snprintf(sp->sounds_dir, sizeof(sp->sounds_dir), "%s", cfg->audio_sounds_dir);
    snprintf(sp->mpg123_bin, sizeof(sp->mpg123_bin), "%s", cfg->audio_mpg123);
    sp->mpd = mpd;
    sp->has_mpg123 = binary_exists(sp->mpg123_bin);
    if (!sp->has_mpg123) {
        log_msg("WARN: binario '%s' no encontrado; locuciones TTS deshabilitadas", sp->mpg123_bin);
    }
    if (access(sp->sounds_dir, R_OK | X_OK) != 0) {
        log_msg("WARN: directorio de sonidos no accesible '%s'", sp->sounds_dir);
    }
    pthread_mutex_init(&sp->lock, NULL);
    pthread_cond_init(&sp->cond, NULL);
    atomic_init(&sp->stop, false);
    pthread_create(&sp->thread, NULL, sound_worker, sp);
}

static void sound_enqueue(SoundPlayer *sp, const char *c1, const char *c2, bool pause_mpd, bool flush_pending) {
    if (!sp->has_mpg123) return;
    SoundItem item;
    memset(&item, 0, sizeof(item));
    item.pause_mpd = pause_mpd;
    char tmp[MAX_PATH_LEN + 80];
    if (c1 && sound_file_exists(sp, c1, tmp, sizeof(tmp))) {
        snprintf(item.clips[item.count++], 64, "%s", c1);
    }
    if (c2 && sound_file_exists(sp, c2, tmp, sizeof(tmp))) {
        snprintf(item.clips[item.count++], 64, "%s", c2);
    }
    if (item.count == 0) return;

    pthread_mutex_lock(&sp->lock);
    if (flush_pending) {
        sp->q_head = 0;
        sp->q_tail = 0;
        sp->q_len = 0;
    }
    if (sp->q_len < SOUND_QUEUE_CAP) {
        sp->queue[sp->q_tail] = item;
        sp->q_tail = (sp->q_tail + 1) % SOUND_QUEUE_CAP;
        sp->q_len++;
        pthread_cond_signal(&sp->cond);
    }
    pthread_mutex_unlock(&sp->lock);
}

static void sound_shutdown(SoundPlayer *sp) {
    pthread_mutex_lock(&sp->lock);
    atomic_store(&sp->stop, true);
    pthread_cond_broadcast(&sp->cond);
    pthread_mutex_unlock(&sp->lock);
    pthread_join(sp->thread, NULL);
}

/* ------------------------------------------------------------------------- */
/* Botones GPIO vía <linux/gpio.h> (3 botones: 1 arriba + 2 abajo)           */
/* ------------------------------------------------------------------------- */
typedef enum {
    GPIO_EVT_NONE = 0,
    GPIO_EVT_BLACK_SHORT,
    GPIO_EVT_BLACK_LONG,
    GPIO_EVT_WHITE_SHORT,
    GPIO_EVT_WHITE_LONG,
    GPIO_EVT_RED_SHORT,
    GPIO_EVT_RED_LONG
} GPIOEvent;

typedef struct {
    int pin;
    bool has_press;
    double press_ts;
    double last_edge;
    bool prev_pressed;
    bool long_fired;
} ButtonState;

typedef struct {
    int line_fd;
    int num_lines;
    double debounce;
    double long_press;
    double min_press;
    ButtonState btns[3]; /* 0: negro (arriba), 1: blanco (abajo), 2: rojo (abajo) */
} GPIOController;

static void gpio_init(GPIOController *g, const AppConfig *cfg) {
    memset(g, 0, sizeof(*g));
    g->line_fd = -1;
    g->btns[0].pin = cfg->gpio_black;
    g->btns[1].pin = cfg->gpio_white;
    g->btns[2].pin = cfg->gpio_red;
    g->num_lines = (cfg->gpio_red >= 0) ? 3 : 2;
    g->debounce = cfg->gpio_debounce;
    g->long_press = cfg->gpio_long_press;
    g->min_press = cfg->gpio_min_press;

    const char *chips[] = {"/dev/gpiochip0", "/dev/gpiochip4"};
    bool perm_denied = false;
    for (int i = 0; i < 2; i++) {
        int chip_fd = open(chips[i], O_RDONLY);
        if (chip_fd < 0) {
            if (errno == EACCES) perm_denied = true;
            continue;
        }

        struct gpiohandle_request req;
        memset(&req, 0, sizeof(req));
        for (int b = 0; b < g->num_lines; b++) {
            req.lineoffsets[b] = (uint32_t)g->btns[b].pin;
        }
        req.lines = (uint32_t)g->num_lines;
        snprintf(req.consumer_label, sizeof(req.consumer_label), "multimedia");
        req.flags = GPIOHANDLE_REQUEST_INPUT | GPIOHANDLE_REQUEST_BIAS_PULL_UP;

        if (ioctl(chip_fd, GPIO_GET_LINEHANDLE_IOCTL, &req) < 0) {
            req.flags = GPIOHANDLE_REQUEST_INPUT;
            if (ioctl(chip_fd, GPIO_GET_LINEHANDLE_IOCTL, &req) < 0) {
                close(chip_fd);
                continue;
            }
        }
        close(chip_fd);
        g->line_fd = req.fd;
        if (g->num_lines == 3) {
            log_msg("GPIO 3 botones en %s: negro=%d (arriba), blanco=%d (abajo izq), rojo=%d (abajo der)",
                    chips[i], g->btns[0].pin, g->btns[1].pin, g->btns[2].pin);
        } else {
            log_msg("GPIO 2 botones en %s: negro=%d, blanco=%d",
                    chips[i], g->btns[0].pin, g->btns[1].pin);
        }
        return;
    }
    log_msg("WARN: GPIO no disponible (/dev/gpiochip0)%s",
            perm_denied ? " [revisa grupo 'gpio']" : "");
}

static void gpio_shutdown(GPIOController *g) {
    if (g->line_fd >= 0) {
        close(g->line_fd);
        g->line_fd = -1;
    }
}

typedef void (*GPIOEventCb)(GPIOEvent evt, void *ctx);

static void gpio_poll(GPIOController *g, double now, GPIOEventCb cb, void *ctx) {
    if (g->line_fd < 0) return;
    struct gpiohandle_data data;
    memset(&data, 0, sizeof(data));
    if (ioctl(g->line_fd, GPIOHANDLE_GET_LINE_VALUES_IOCTL, &data) < 0) return;

    static const GPIOEvent short_evts[3] = {
        GPIO_EVT_BLACK_SHORT, GPIO_EVT_WHITE_SHORT, GPIO_EVT_RED_SHORT
    };
    static const GPIOEvent long_evts[3] = {
        GPIO_EVT_BLACK_LONG, GPIO_EVT_WHITE_LONG, GPIO_EVT_RED_LONG
    };

    for (int i = 0; i < g->num_lines; i++) {
        ButtonState *b = &g->btns[i];
        bool pressed = (data.values[i] == 0);

        if (pressed && !b->prev_pressed) {
            if ((now - b->last_edge) >= g->debounce) {
                b->press_ts = now;
                b->last_edge = now;
                b->has_press = true;
                b->long_fired = false;
            }
        } else if (pressed && b->has_press && !b->long_fired) {
            if ((now - b->press_ts) >= g->long_press) {
                b->long_fired = true;
                cb(long_evts[i], ctx);
            }
        } else if (!pressed && b->prev_pressed) {
            if (b->has_press && !b->long_fired) {
                double dur = now - b->press_ts;
                if (dur >= g->min_press) {
                    cb(short_evts[i], ctx);
                }
            }
            b->has_press = false;
            b->long_fired = false;
            b->last_edge = now;
        }
        b->prev_pressed = pressed;
    }
}

/* ------------------------------------------------------------------------- */
/* Métricas del sistema y red                                                */
/* ------------------------------------------------------------------------- */
typedef struct {
    unsigned long long prev_total;
    unsigned long long prev_idle;
    double last_cpu_ts;
    double cached_cpu;
} SysMetrics;

static double sys_cpu_percent(SysMetrics *sm) {
    double now = now_sec();
    if (sm->last_cpu_ts > 0.0 && (now - sm->last_cpu_ts) < 1.0) {
        return sm->cached_cpu;
    }
    FILE *f = fopen("/proc/stat", "r");
    if (!f) return sm->cached_cpu;

    unsigned long long user = 0, nice = 0, sys = 0, idle = 0, iowait = 0, irq = 0, sirq = 0, steal = 0;
    int n = fscanf(f, "cpu %llu %llu %llu %llu %llu %llu %llu %llu",
                   &user, &nice, &sys, &idle, &iowait, &irq, &sirq, &steal);
    fclose(f);
    if (n < 4) return sm->cached_cpu;

    unsigned long long idle_all = idle + iowait;
    unsigned long long total = user + nice + sys + idle_all + irq + sirq + steal;

    if (sm->prev_total > 0 && total > sm->prev_total) {
        unsigned long long d_total = total - sm->prev_total;
        unsigned long long d_idle = (idle_all >= sm->prev_idle) ? (idle_all - sm->prev_idle) : 0;
        sm->cached_cpu = 100.0 * (double)(d_total - d_idle) / (double)d_total;
    }
    sm->prev_total = total;
    sm->prev_idle = idle_all;
    sm->last_cpu_ts = now;
    return sm->cached_cpu;
}

static double sys_ram_percent(void) {
    FILE *f = fopen("/proc/meminfo", "r");
    if (!f) return 0.0;
    char line[256];
    unsigned long long total = 0, avail = 0;
    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, "MemTotal: %llu kB", &total) == 1) continue;
        if (sscanf(line, "MemAvailable: %llu kB", &avail) == 1) break;
    }
    fclose(f);
    if (total == 0) return 0.0;
    return 100.0 * (double)(total - avail) / (double)total;
}

static double sys_disk_percent(const char *path) {
    struct statvfs sv;
    if (statvfs(path, &sv) != 0 || sv.f_blocks == 0) return 0.0;
    unsigned long long used = sv.f_blocks - sv.f_bfree;
    unsigned long long avail_total = used + sv.f_bavail;
    if (avail_total == 0) return 0.0;
    return 100.0 * (double)used / (double)avail_total;
}

static bool sys_is_mountpoint(const char *path) {
    struct stat st_path, st_parent;
    if (stat(path, &st_path) != 0) return false;
    char parent[MAX_PATH_LEN + 4];
    snprintf(parent, sizeof(parent), "%s/..", path);
    if (stat(parent, &st_parent) != 0) return false;
    return st_path.st_dev != st_parent.st_dev;
}

static double sys_cpu_temp(void) {
    FILE *f = fopen("/sys/class/thermal/thermal_zone0/temp", "r");
    if (!f) return 0.0;
    long raw = 0;
    if (fscanf(f, "%ld", &raw) != 1) raw = 0;
    fclose(f);
    return (double)raw / 1000.0;
}

static void net_get_type(char *out, size_t sz) {
    FILE *f = fopen("/proc/net/route", "r");
    if (f) {
        char line[256];
        while (fgets(line, sizeof(line), f)) {
            char iface[64], dest[64];
            if (sscanf(line, "%63s %63s", iface, dest) == 2 && strcmp(dest, "00000000") == 0) {
                snprintf(out, sz, "%s", iface);
                fclose(f);
                return;
            }
        }
        fclose(f);
    }
    snprintf(out, sz, "desconocida");
}

static void net_get_ip(char *out, size_t sz) {
    char prefer[64];
    net_get_type(prefer, sizeof(prefer));

    struct ifaddrs *ifap = NULL;
    if (getifaddrs(&ifap) != 0) {
        snprintf(out, sz, "Sin red");
        return;
    }

    char fallback[INET_ADDRSTRLEN] = "";
    for (const struct ifaddrs *ifa = ifap; ifa; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
        if (!(ifa->ifa_flags & IFF_UP) || (ifa->ifa_flags & IFF_LOOPBACK)) continue;
        char ip[INET_ADDRSTRLEN];
        if (!inet_ntop(AF_INET, &((const struct sockaddr_in *)ifa->ifa_addr)->sin_addr,
                       ip, sizeof(ip))) {
            continue;
        }
        if (strncmp(ip, "169.254.", 8) == 0) continue;
        if (strcmp(ifa->ifa_name, prefer) == 0) {
            snprintf(out, sz, "%s", ip);
            freeifaddrs(ifap);
            return;
        }
        if (!fallback[0]) snprintf(fallback, sizeof(fallback), "%s", ip);
    }
    freeifaddrs(ifap);
    snprintf(out, sz, "%s", fallback[0] ? fallback : "Sin red");
}

/* ------------------------------------------------------------------------- */
/* Páginas OLED (diseño moderno 128x64)                                      */
/* ------------------------------------------------------------------------- */
static void oled_page_clock(OLEDDisplay *d, MPDController *mpd) {
    time_t t = time(NULL);
    struct tm tm_now;
    localtime_r(&t, &tm_now);

    char fecha[32], hm[16], sec[8];
    strftime(fecha, sizeof(fecha), "%d/%m/%Y", &tm_now);
    strftime(hm, sizeof(hm), "%H:%M", &tm_now);
    strftime(sec, sizeof(sec), ":%S", &tm_now);

    char icon[16];
    bool playing = mpd_get_state(mpd, false, NULL, 0, NULL, 0, icon, sizeof(icon));
    oled_header_modern(d, fecha, 0, 6, playing);

    int w_hm = oled_text_width(d, FONT_GRANDE, hm);
    int w_sec = oled_text_width(d, FONT_MEDIA, sec);
    int total_w = w_hm + w_sec + 2;
    int x = (d->width - total_w) / 2;
    if (x < 2) x = 2;
    oled_draw_text(d, FONT_GRANDE, x, 19, hm);
    oled_draw_text(d, FONT_MEDIA, x + w_hm + 2, 26, sec);

    oled_dotted_hline(d, 2, d->width - 3, 50);
    static const char *dias[7] = {"DOM", "LUN", "MAR", "MIE", "JUE", "VIE", "SAB"};
    int wday = (tm_now.tm_wday >= 0 && tm_now.tm_wday < 7) ? tm_now.tm_wday : 0;
    oled_draw_micro_text(d, 3, 54, dias[wday], true);

    const char *st = playing ? "MPD: PLAY" : (strcmp(icon, "pausa") == 0 ? "MPD: PAUSA" : "MPD: STOP");
    int sw = oled_micro_width(st);
    oled_draw_micro_text(d, d->width - sw - 3, 54, st, true);
}

static void oled_page_net(OLEDDisplay *d, MPDController *mpd) {
    char tipo[64], ip[64];
    net_get_type(tipo, sizeof(tipo));
    net_get_ip(ip, sizeof(ip));

    bool playing = mpd_is_playing(mpd, false);
    oled_header_modern(d, "RED", 1, 6, playing);

    oled_draw_round_rect(d, 2, 18, d->width - 4, 28, 3);
    FontId fid = FONT_IP;
    if (oled_text_width(d, fid, ip) > d->width - 14) fid = FONT_BOLD;
    int x = (d->width - oled_text_width(d, fid, ip)) / 2;
    if (x < 6) x = 6;
    oled_draw_text(d, fid, x, 24, ip);

    oled_dotted_hline(d, 2, d->width - 3, 50);
    char iface_up[32];
    snprintf(iface_up, sizeof(iface_up), "%.20s", tipo);
    for (int i = 0; iface_up[i]; i++) iface_up[i] = (char)toupper((unsigned char)iface_up[i]);
    oled_draw_micro_text(d, 3, 54, iface_up, true);

    const char *link_txt = (strcmp(ip, "Sin red") == 0) ? "DESCONECTADO" : "EN LINEA";
    int lw = oled_micro_width(link_txt);
    oled_draw_micro_text(d, d->width - lw - 3, 54, link_txt, true);
}

static void oled_page_system(OLEDDisplay *d, SysMetrics *sm, MPDController *mpd) {
    bool playing = mpd_is_playing(mpd, false);
    oled_header_modern(d, "SISTEMA", 2, 6, playing);

    double cpu = sys_cpu_percent(sm);
    double ram = sys_ram_percent();
    double sd = sys_disk_percent("/");
    double temp = sys_cpu_temp();

    char buf[32];
    snprintf(buf, sizeof(buf), "CPU %3.0f%%", cpu);
    oled_draw_micro_text(d, 3, 19, buf, true);
    oled_progress_bar(d, 56, 18, 70, 8, cpu);

    snprintf(buf, sizeof(buf), "RAM %3.0f%%", ram);
    oled_draw_micro_text(d, 3, 30, buf, true);
    oled_progress_bar(d, 56, 29, 70, 8, ram);

    snprintf(buf, sizeof(buf), "SD  %3.0f%%", sd);
    oled_draw_micro_text(d, 3, 41, buf, true);
    oled_progress_bar(d, 56, 40, 70, 8, sd);

    oled_dotted_hline(d, 2, d->width - 3, 51);
    snprintf(buf, sizeof(buf), "TEMP %.1fC", temp);
    oled_draw_micro_text(d, 3, 55, buf, true);
    const char *arch = "ARM64 1GB";
    oled_draw_micro_text(d, d->width - oled_micro_width(arch) - 3, 55, arch, true);
}

static void oled_page_uptime(OLEDDisplay *d, SysMetrics *sm, MPDController *mpd) {
    bool playing = mpd_is_playing(mpd, false);
    oled_header_modern(d, "UPTIME", 3, 6, playing);

    char texto[48] = "N/D";
    FILE *f = fopen("/proc/uptime", "r");
    if (f) {
        double segs = 0.0;
        if (fscanf(f, "%lf", &segs) == 1) {
            long total = (long)segs;
            long dias = total / 86400;
            long horas = (total % 86400) / 3600;
            long mins = (total % 3600) / 60;
            if (dias > 0) snprintf(texto, sizeof(texto), "%ldd %ldh %ldm", dias, horas, mins);
            else snprintf(texto, sizeof(texto), "%ldh %ldm", horas, mins);
        }
        fclose(f);
    }

    oled_draw_round_rect(d, 2, 18, d->width - 4, 28, 3);
    FontId fid = FONT_GRANDE;
    if (oled_text_width(d, fid, texto) > d->width - 14) fid = FONT_IP;
    if (oled_text_width(d, fid, texto) > d->width - 14) fid = FONT_BOLD;
    int x = (d->width - oled_text_width(d, fid, texto)) / 2;
    if (x < 6) x = 6;
    oled_draw_text(d, fid, x, 20, texto);

    oled_dotted_hline(d, 2, d->width - 3, 50);
    char left[24], right[24];
    snprintf(left, sizeof(left), "CPU %.0f%%", sys_cpu_percent(sm));
    snprintf(right, sizeof(right), "TEMP %.1fC", sys_cpu_temp());
    oled_draw_micro_text(d, 3, 54, left, true);
    oled_draw_micro_text(d, d->width - oled_micro_width(right) - 3, 54, right, true);
}

static void oled_page_disks(OLEDDisplay *d, const char *ssd_path, MPDController *mpd) {
    bool playing = mpd_is_playing(mpd, false);
    oled_header_modern(d, "DISCOS", 4, 6, playing);

    double uso_sd = sys_disk_percent("/");
    char pct[16];
    oled_draw_micro_text(d, 3, 18, "SD /", true);
    snprintf(pct, sizeof(pct), "%.0f%%", uso_sd);
    oled_draw_micro_text(d, d->width - oled_micro_width(pct) - 3, 18, pct, true);
    oled_progress_bar(d, 2, 27, d->width - 4, 8, uso_sd);

    oled_draw_micro_text(d, 3, 40, "SSD", true);
    if (sys_is_mountpoint(ssd_path)) {
        double uso_ssd = sys_disk_percent(ssd_path);
        snprintf(pct, sizeof(pct), "%.0f%%", uso_ssd);
        oled_draw_micro_text(d, d->width - oled_micro_width(pct) - 3, 40, pct, true);
        oled_progress_bar(d, 2, 49, d->width - 4, 8, uso_ssd);
    } else {
        const char *st = "NO MONTADO";
        oled_draw_micro_text(d, d->width - oled_micro_width(st) - 3, 40, st, true);
        oled_draw_round_rect(d, 2, 49, d->width - 4, 8, 2);
        const char *msg = "SIN UNIDAD";
        oled_draw_micro_text(d, (d->width - oled_micro_width(msg)) / 2, 50, msg, true);
    }
}

static void oled_page_mpd(OLEDDisplay *d, MPDController *mpd, double sleep_scroll) {
    char titulo[MAX_STR_LEN], artista[MAX_STR_LEN], icon[16];
    bool playing = mpd_get_state(mpd, false, titulo, sizeof(titulo), artista, sizeof(artista), icon, sizeof(icon));
    oled_header_modern(d, "MPD", 5, 6, playing);

    int vol = mpd_get_cached_volume(mpd);

    if (!titulo[0] && !artista[0]) {
        oled_draw_round_rect(d, 2, 18, d->width - 4, 28, 3);
        const char *idle_txt = "Sin reproduccion";
        int ix = (d->width - oled_text_width(d, FONT_NORMAL, idle_txt)) / 2;
        oled_draw_text(d, FONT_NORMAL, ix, 26, idle_txt);
        oled_dotted_hline(d, 2, d->width - 3, 50);
        oled_draw_micro_text(d, 3, 54, "N:PLAY/MENU", true);
        if (vol >= 0) {
            char vtxt[16];
            snprintf(vtxt, sizeof(vtxt), "VOL %d%%", vol);
            oled_draw_micro_text(d, d->width - oled_micro_width(vtxt) - 3, 54, vtxt, true);
        }
        return;
    }

    const char *art_src = artista[0] ? artista : "Desconocido";
    const char *tit_src = titulo[0] ? titulo : "Sin titulo";

    char art_fit[MAX_STR_LEN];
    oled_truncate(d, FONT_NORMAL, art_src, art_fit, sizeof(art_fit), d->width - 6);
    oled_draw_text(d, FONT_NORMAL, 3, 17, art_fit);

    int tw = oled_text_width(d, FONT_BOLD_MEDIA, tit_src);
    double now = now_sec();
    if (strcmp(tit_src, d->mpd_scroll_text) != 0) {
        snprintf(d->mpd_scroll_text, sizeof(d->mpd_scroll_text), "%s", tit_src);
        d->mpd_scroll_width = tw;
        d->mpd_scroll_x = 3;
        d->mpd_scroll_last = now;
        d->mpd_scroll_done = false;
        d->mpd_scroll_done_time = 0.0;
    }

    if (tw > d->width - 6) {
        if (!d->mpd_scroll_done && (now - d->mpd_scroll_last) >= sleep_scroll) {
            d->mpd_scroll_x -= 3;
            d->mpd_scroll_last = now;
        }
        if (!d->mpd_scroll_done && (d->mpd_scroll_x + d->mpd_scroll_width) <= (d->width - 4)) {
            d->mpd_scroll_done = true;
            d->mpd_scroll_done_time = now;
        }
        if (d->mpd_scroll_done && (now - d->mpd_scroll_done_time) >= 1.0) {
            d->mpd_scroll_x = 3;
            d->mpd_scroll_done = false;
            d->mpd_scroll_done_time = 0.0;
            d->mpd_scroll_last = now;
        }
    }

    oled_draw_text(d, FONT_BOLD_MEDIA, d->mpd_scroll_x, 30, tit_src);

    oled_dotted_hline(d, 2, d->width - 3, 50);
    const char *st = playing ? "PLAY" : (strcmp(icon, "pausa") == 0 ? "PAUSA" : "STOP");
    oled_draw_micro_text(d, 3, 54, st, true);
    if (vol >= 0) {
        char vtxt[16];
        snprintf(vtxt, sizeof(vtxt), "VOL %d%%", vol);
        oled_draw_micro_text(d, d->width - oled_micro_width(vtxt) - 3, 54, vtxt, true);
    }
}

static void oled_draw_info_page(OLEDDisplay *d, int idx, SysMetrics *sm, MPDController *mpd, const AppConfig *cfg) {
    if (d->i2c_fd < 0) return;
    oled_clear_fb(d);
    switch (idx % 6) {
        case 0: oled_page_clock(d, mpd); break;
        case 1: oled_page_net(d, mpd); break;
        case 2: oled_page_system(d, sm, mpd); break;
        case 3: oled_page_uptime(d, sm, mpd); break;
        case 4: oled_page_disks(d, cfg->ui_ssd_mount_path, mpd); break;
        case 5: oled_page_mpd(d, mpd, cfg->ui_sleep_mpd_scroll); break;
    }
    oled_flush(d, false);
}

/* ------------------------------------------------------------------------- */
/* Aplicación principal                                                      */
/* ------------------------------------------------------------------------- */
typedef enum {
    APP_NORMAL = 0,
    APP_MENU,
    APP_VOLUMEN
} AppState;

static volatile sig_atomic_t g_running = 1;

static void on_sigterm(int sig) {
    (void)sig;
    g_running = 0;
}

typedef struct {
    AppConfig cfg;
    OLEDDisplay oled;
    CAVAManager cava;
    MPDController mpd;
    SoundPlayer sound;
    GPIOController gpio;
    SysMetrics metrics;

    AppState state;
    int menu_opt;
    int page_idx;
    double phase_start;
    bool phase_bars;
    double last_page_change;
    double last_mpd_check;
    double last_render;
    bool music_playing;
    double pause_since;
    double last_activity;   /* último evento (música o botón) para el idle-off de la OLED */
    int oled_idle;          /* 1 = panel apagado por inactividad */
} MultimediaApp;

static void reset_mpd_scroll(OLEDDisplay *d) {
    d->mpd_scroll_text[0] = '\0';
    d->mpd_scroll_width = 0;
    d->mpd_scroll_x = 0;
    d->mpd_scroll_last = 0.0;
    d->mpd_scroll_done = false;
    d->mpd_scroll_done_time = 0.0;
}

static void app_adjust_volume(MultimediaApp *app, int delta) {
    int vol = mpd_volume_delta(&app->mpd, delta);
    if (vol < 0) {
        oled_show_volume(&app->oled, -1);
        return;
    }
    int vol_tts = ((vol + 2) / 5) * 5;
    if (vol_tts > 100) vol_tts = 100;
    char clip[24];
    snprintf(clip, sizeof(clip), "vol_%d", vol_tts);
    sound_enqueue(&app->sound, clip, NULL, true, true);
    oled_show_volume(&app->oled, vol);
}

static void app_exit_overlay_mode(MultimediaApp *app) {
    app->state = APP_NORMAL;
    app->oled.override_until = 0.0;
    app->last_render = 0.0;
    log_msg("Volviendo a modo normal");
    sound_enqueue(&app->sound, "saliendo", NULL, true, true);
}

static void app_switch_oled_view(MultimediaApp *app) {
    double now = now_sec();
    app->oled.override_until = 0.0;
    app->last_render = 0.0;
    if (app->music_playing && app->phase_bars) {
        app->phase_bars = false;
        app->phase_start = now;
        app->page_idx = 0;
        app->last_page_change = now;
        reset_mpd_scroll(&app->oled);
        cava_stop(&app->cava);
        log_msg("Vista OLED manual: páginas de información");
    } else if (app->music_playing && app->page_idx == 5) {
        app->phase_bars = true;
        app->phase_start = now;
        cava_start(&app->cava);
        log_msg("Vista OLED manual: espectro CAVA");
    } else {
        app->page_idx = (app->page_idx + 1) % 6;
        app->phase_start = now;
        app->last_page_change = now;
        if (app->page_idx == 5) reset_mpd_scroll(&app->oled);
        log_msg("Vista OLED manual: página %d", app->page_idx);
    }
}

static void app_confirm_option(MultimediaApp *app) {
    const char *opt = app->cfg.menu_options[app->menu_opt];
    log_msg("Confirmando: %s", opt);

    if (strcmp(opt, "Radio HCJB") == 0) {
        sound_enqueue(&app->sound, "cargando_radio", NULL, true, true);
        oled_show_override(&app->oled, "cargando", "RADIO HCJB", 3.0, false);
        mpd_clear_add_url(&app->mpd, app->cfg.mpd_hcjb_url);
        app->state = APP_NORMAL;
    } else if (strcmp(opt, "Favoritos") == 0) {
        sound_enqueue(&app->sound, "cargando_musica", NULL, true, true);
        oled_show_override(&app->oled, "cargando", "FAVORITOS", 3.0, false);
        mpd_findadd_artist(&app->mpd, app->cfg.mpd_favorite_artist);
        app->state = APP_NORMAL;
    } else if (strcmp(opt, "Aleatorio todo") == 0) {
        sound_enqueue(&app->sound, "cargando_musica", NULL, true, true);
        oled_show_override(&app->oled, "cargando", "ALEATORIO TODO", 3.0, false);
        mpd_add_random_library(&app->mpd);
        app->state = APP_NORMAL;
    } else if (strcmp(opt, "Volumen") == 0) {
        int vol = mpd_get_current_volume(&app->mpd);
        sound_enqueue(&app->sound, "volumen_modo", NULL, true, true);
        oled_show_volume(&app->oled, vol);
        app->state = APP_VOLUMEN;
        log_msg("Entrando en modo volumen");
    } else if (strcmp(opt, "Detener") == 0) {
        mpd_simple_cmd(&app->mpd, "stop");
        sound_enqueue(&app->sound, "stop", NULL, false, true);
        oled_show_override(&app->oled, "stop", "DETENIDO", 2.0, false);
        app->state = APP_NORMAL;
    }
}

static void app_menu_step(MultimediaApp *app, int delta) {
    app->menu_opt = (app->menu_opt + delta + app->cfg.menu_count) % app->cfg.menu_count;
    char clip[24];
    snprintf(clip, sizeof(clip), "opcion_%d", app->menu_opt + 1);
    oled_show_menu(&app->oled, &app->cfg, app->menu_opt);
    sound_enqueue(&app->sound, clip, NULL, true, true);
}

static void app_render(MultimediaApp *app, double now);

static void app_on_gpio(GPIOEvent evt, void *ctx) {
    MultimediaApp *app = (MultimediaApp *)ctx;
    log_msg("GPIO evento: %d (estado=%d)", (int)evt, (int)app->state);

    /* Cualquier pulsación es actividad: reinicia el temporizador de inactividad
       de la OLED y la reenciende al instante si estaba apagada. */
    app->last_activity = now_sec();
    if (app->oled_idle) {
        log_msg("OLED reencendida por inactividad (botón)");
        oled_wake(&app->oled);
        app->oled_idle = false;
        app->last_render = 0.0;
        app_render(app, app->last_activity);
    }

    switch (evt) {
        case GPIO_EVT_BLACK_SHORT:
            if (app->state == APP_VOLUMEN) {
                app_exit_overlay_mode(app);
            } else if (app->state == APP_MENU) {
                app_confirm_option(app);
            } else {
                bool playing = mpd_toggle(&app->mpd);
                if (playing) {
                    sound_enqueue(&app->sound, "play", NULL, true, true);
                    oled_show_override(&app->oled, "play", "PLAY", 2.0, false);
                } else {
                    sound_enqueue(&app->sound, "pausa", NULL, true, true);
                    oled_show_override(&app->oled, "pausa", "PAUSA", 2.0, false);
                }
            }
            break;

        case GPIO_EVT_BLACK_LONG:
            if (app->state == APP_MENU || app->state == APP_VOLUMEN) {
                app_exit_overlay_mode(app);
            } else {
                app->state = APP_MENU;
                app->menu_opt = 0;
                log_msg("Entrando en menu");
                oled_show_menu(&app->oled, &app->cfg, 0);
                sound_enqueue(&app->sound, "menu", "opcion_1", true, true);
            }
            break;

        case GPIO_EVT_WHITE_SHORT:
            if (app->state == APP_VOLUMEN) {
                app_adjust_volume(app, -5);
            } else if (app->state == APP_MENU) {
                app_menu_step(app, -1);
            } else {
                mpd_simple_cmd(&app->mpd, "previous");
                sound_enqueue(&app->sound, "anterior", NULL, true, true);
                oled_show_override(&app->oled, "anterior", "ANTERIOR", 2.0, false);
            }
            break;

        case GPIO_EVT_WHITE_LONG:
            if (app->state == APP_VOLUMEN) {
                app_adjust_volume(app, -10);
            } else if (app->state == APP_MENU) {
                app_exit_overlay_mode(app);
            } else {
                int vol = mpd_get_current_volume(&app->mpd);
                sound_enqueue(&app->sound, "volumen_modo", NULL, true, true);
                oled_show_volume(&app->oled, vol);
                app->state = APP_VOLUMEN;
                log_msg("Entrando directo en modo volumen");
            }
            break;

        case GPIO_EVT_RED_SHORT:
            if (app->state == APP_VOLUMEN) {
                app_adjust_volume(app, +5);
            } else if (app->state == APP_MENU) {
                app_menu_step(app, +1);
            } else {
                mpd_simple_cmd(&app->mpd, "next");
                sound_enqueue(&app->sound, "siguiente", NULL, true, true);
                oled_show_override(&app->oled, "siguiente", "SIGUIENTE", 2.0, false);
            }
            break;

        case GPIO_EVT_RED_LONG:
            if (app->state == APP_VOLUMEN) {
                app_adjust_volume(app, +10);
            } else if (app->state == APP_MENU) {
                app_menu_step(app, +1);
            } else {
                app_switch_oled_view(app);
            }
            break;

        default:
            break;
    }
}

static void app_render(MultimediaApp *app, double now) {
    if (now < app->oled.override_until) return;
    if (app->oled_idle) return;

    double interval;
    if (app->phase_bars && app->music_playing) {
        interval = app->cfg.ui_sleep_bars;
    } else if (app->page_idx == 5 && app->oled.mpd_scroll_width > app->oled.width - 2) {
        interval = app->cfg.ui_sleep_mpd_scroll;
    } else {
        interval = app->cfg.ui_sleep_info;
    }

    if ((now - app->last_render) < interval) return;
    app->last_render = now;

    if (app->phase_bars && app->music_playing) {
        int bars[MAX_BARS];
        cava_snapshot(&app->cava, bars);
        oled_draw_bars(&app->oled, bars, app->cava.num_bars, app->cfg.cava_ascii_max);
    } else {
        oled_draw_info_page(&app->oled, app->page_idx, &app->metrics, &app->mpd, &app->cfg);
    }
}

static void app_tick(MultimediaApp *app, double now) {
    if ((now - app->last_mpd_check) >= app->cfg.ui_check_mpd_interval) {
        bool nuevo = mpd_is_playing(&app->mpd, false);
        if (nuevo != app->music_playing) {
            app->music_playing = nuevo;
            app->phase_start = now;
            app->page_idx = 0;
            app->last_page_change = now;
            reset_mpd_scroll(&app->oled);
            if (nuevo) {
                app->phase_bars = true;
                app->pause_since = 0.0;
                app->last_activity = now;
                cava_start(&app->cava);
            } else {
                app->phase_bars = false;
                app->pause_since = now;
            }
        }
        app->last_mpd_check = now;
    }

    /* CAVA vive mientras MPD reproduce, también durante las páginas de info:
       así /tmp/mpd.fifo se drena de forma continua y MPD no descarta audio al
       llenarse el pipe. Ese descarte era la causa de que el visualizador se
       quedara ~24 s atras por cada vuelta de paginas. */
    if (app->music_playing) {
        app->pause_since = 0.0;
        if (cava_is_dead(&app->cava)) {
            cava_stop(&app->cava);
        }
        if (!atomic_load(&app->cava.running)) {
            cava_start(&app->cava);
        }
    } else if (atomic_load(&app->cava.running)) {
        /* Parado o en pausa: se mantiene un margen para no reiniciar CAVA por
           microcortes; pasado el margen se apaga (ahorra ~23 % de un nucleo). */
        if (app->pause_since <= 0.0) {
            app->pause_since = now;
        } else if ((now - app->pause_since) >= CAVA_STOP_GRACE_SECONDS) {
            cava_stop(&app->cava);
            app->pause_since = 0.0;
        }
    }

    if (app->phase_bars && app->music_playing) {
        if ((now - app->phase_start) >= (double)app->cfg.ui_bars_seconds) {
            app->phase_bars = false;
            app->phase_start = now;
            app->page_idx = 0;
            app->last_page_change = now;
            reset_mpd_scroll(&app->oled);
            /* CAVA NO se detiene aqui: sigue drenando el FIFO mientras MPD
               reproduce, aunque la OLED muestre paginas de informacion. */
        }
    } else {
        double info_dur = (double)(app->cfg.ui_info_seconds_per_page * 6);
        if (app->music_playing && (now - app->phase_start) >= info_dur) {
            app->phase_bars = true;
            app->phase_start = now;
        } else if ((now - app->last_page_change) >= (double)app->cfg.ui_info_seconds_per_page) {
            app->page_idx = (app->page_idx + 1) % 6;
            app->last_page_change = now;
            if (app->page_idx == 5) reset_mpd_scroll(&app->oled);
        }
    }

    /* Idle-off de la OLED: si no hay musica sonando ni hubo actividad de boton
       en los últimos oled_idle_seconds, se apaga el panel (solo el display, no
       se cierra el fd I2C). Con musica o al pulsar cualquier boton se reenciende
       al instante. pause_since/CAVA no participan: la musica por si sola mantiene
       la pantalla encendida. */
    if (app->cfg.oled_idle_seconds > 0.0 && app->oled.i2c_fd >= 0) {
        bool inactivo = !app->music_playing &&
                        (now - app->last_activity) >= app->cfg.oled_idle_seconds;
        if (inactivo && !app->oled_idle) {
            if (ssd1306_cmd(app->oled.i2c_fd, 0xAE) == 0) {
                log_msg("OLED apagada por inactividad (%.0f s)",
                        app->cfg.oled_idle_seconds);
            }
            app->oled_idle = true;
        } else if (!inactivo && app->oled_idle) {
            oled_wake(&app->oled);
            oled_flush(&app->oled, true);
            app->last_render = 0.0;
            app->oled_idle = false;
            log_msg("OLED reencendida por actividad");
        }
    }

    app_render(app, now);
}

int main(int argc, char **argv) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_sigterm;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    char base_dir[MAX_PATH_LEN];
    get_base_dir(base_dir, sizeof(base_dir));

    char cfg_path[MAX_PATH_LEN + 32];
    if (argc > 1 && argv[1][0]) {
        snprintf(cfg_path, sizeof(cfg_path), "%s", argv[1]);
    } else {
        snprintf(cfg_path, sizeof(cfg_path), "%s/config.yaml", base_dir);
        if (access(cfg_path, R_OK) != 0 && access("config.yaml", R_OK) == 0) {
            snprintf(cfg_path, sizeof(cfg_path), "config.yaml");
        }
    }

    MultimediaApp app;
    memset(&app, 0, sizeof(app));
    config_init_defaults(&app.cfg, base_dir);
    if (access(cfg_path, R_OK) == 0) {
        config_load_yaml(&app.cfg, cfg_path);
        log_msg("Configuración cargada: %s", cfg_path);
    } else {
        log_msg("WARN: no se encontró config.yaml (%s); usando valores por defecto", cfg_path);
    }

    oled_init(&app.oled, &app.cfg);
    cava_init(&app.cava, &app.cfg);
    mpd_init(&app.mpd, &app.cfg);
    sound_init(&app.sound, &app.cfg, &app.mpd);
    gpio_init(&app.gpio, &app.cfg);
    sys_cpu_percent(&app.metrics);

    app.state = APP_NORMAL;
    app.phase_start = now_sec();
    app.last_page_change = app.phase_start;

    log_msg("Multimedia unificado (C) iniciado.");
    while (g_running) {
        double now = now_sec();
        gpio_poll(&app.gpio, now, app_on_gpio, &app);
        app_tick(&app, now);
        double rest = app.cfg.gpio_poll_interval - (now_sec() - now);
        if (rest > 0.0) sleep_sec(rest);
    }

    log_msg("Deteniendo multimedia...");
    sound_shutdown(&app.sound);
    cava_stop(&app.cava);
    oled_shutdown(&app.oled);
    gpio_shutdown(&app.gpio);
    log_msg("Multimedia unificado detenido.");
    return 0;
}
