/*
 * tone_pad: a touch piano and a few sound effects, to show the speaker.
 *   - one and a half octaves of piano keys (C4 to F5), four sound colours
 *   - sound-effect buttons, each built from a few tab5_audio_tone_ex() calls
 *   - a volume slider (board-wide speaker volume)
 *   - "the microphones hear": the loudest pitch the microphones pick up, which
 *     shows the speaker really makes sound (and lets you check a key's pitch)
 */
#include <math.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "tab5.h"
#include "tab5_audio.h"

static const char *TAG = "tone_pad";

#define N_FFT 2048

static struct {
    lv_obj_t *vol_label, *hear_label, *wave_btns;
    lv_timer_t *timer;
    bool audio_on;
    tab5_wave_t wave;
    tab5_audio_mic_t mic;
    int16_t *buf;
    float *spec;
} s;

/* ---------------------------------------------------------------- sounds */

static float note_hz(int midi)
{
    return 440.0f * powf(2.0f, (midi - 69) / 12.0f);
}

static void play(tab5_wave_t w, float hz, float hz_end, int ms, int level, int delay)
{
    tab5_tone_t t = { .wave = w, .hz = hz, .hz_end = hz_end, .ms = ms, .level = level, .delay_ms = delay };
    tab5_audio_tone_ex(&t);
}

static void fx_coin(void)
{
    play(TAB5_WAVE_SQUARE, 988, 0, 80, 35, 0);
    play(TAB5_WAVE_SQUARE, 1319, 0, 300, 35, 80);
}

static void fx_laser(void)
{
    play(TAB5_WAVE_SQUARE, 1800, 200, 250, 35, 0);
}

static void fx_siren(void)
{
    for (int i = 0; i < 2; i++) {
        play(TAB5_WAVE_SINE, 600, 1200, 400, 50, i * 800);
        play(TAB5_WAVE_SINE, 1200, 600, 400, 50, i * 800 + 400);
    }
}

static void fx_powerup(void)
{
    const int notes[] = { 60, 64, 67, 72, 76, 79, 84 };
    for (int i = 0; i < 7; i++) {
        play(TAB5_WAVE_TRIANGLE, note_hz(notes[i]), 0, 90, 50, i * 70);
    }
}

static void fx_boom(void)
{
    tab5_tone_t t = { .wave = TAB5_WAVE_NOISE, .hz = 100, .ms = 700, .level = 60, .attack_ms = 2, .release_ms = 650 };
    tab5_audio_tone_ex(&t);
    play(TAB5_WAVE_SINE, 120, 40, 500, 60, 0);
}

static void fx_fail(void)
{
    play(TAB5_WAVE_SAW, 392, 370, 300, 40, 0);
    play(TAB5_WAVE_SAW, 370, 349, 300, 40, 330);
    play(TAB5_WAVE_SAW, 349, 300, 700, 40, 660);
}

static void fx_alarm(void)
{
    for (int i = 0; i < 4; i++) {
        play(TAB5_WAVE_SQUARE, 2000, 0, 100, 30, i * 200);
    }
}

static void fx_melody(void)
{
    /* "Twinkle twinkle little star" */
    const int notes[] = { 60, 60, 67, 67, 69, 69, 67, 0, 65, 65, 64, 64, 62, 62, 60 };
    for (int i = 0; i < 15; i++) {
        if (notes[i]) {
            tab5_tone_t t = { .wave = s.wave, .hz = note_hz(notes[i]), .ms = 280, .level = 45,
                              .delay_ms = i * 300, .release_ms = 150 };
            tab5_audio_tone_ex(&t);
        }
    }
}

static const struct {
    const char *name;
    void (*fn)(void);
} FX[] = {
    { "Coin", fx_coin }, { "Laser", fx_laser }, { "Siren", fx_siren }, { "Power-up", fx_powerup },
    { "Boom", fx_boom }, { "Fail", fx_fail }, { "Alarm", fx_alarm }, { "Melody", fx_melody },
};

/* ---------------------------------------------------------------- UI */

static void key_pressed(lv_event_t *e)
{
    int midi = (int)(intptr_t)lv_event_get_user_data(e);
    tab5_tone_t t = { .wave = s.wave, .hz = note_hz(midi), .ms = 900, .level = 45,
                      .attack_ms = 4, .release_ms = 800 };           /* piano-like fade */
    tab5_audio_tone_ex(&t);
}

static void fx_clicked(lv_event_t *e)
{
    FX[(int)(intptr_t)lv_event_get_user_data(e)].fn();
}

static void stop_clicked(lv_event_t *e)
{
    tab5_audio_stop_all_sounds();
}

static void vol_changed(lv_event_t *e)
{
    int v = lv_slider_get_value(lv_event_get_target(e));
    tab5_audio_set_volume(v);
    lv_label_set_text_fmt(s.vol_label, "Volume %d", v);
}

static void wave_changed(lv_event_t *e)
{
    s.wave = (tab5_wave_t)lv_buttonmatrix_get_selected_button(s.wave_btns);
}

/* What the microphones hear: loudest pitch of the last 128 ms, 5 times a second. */
static void listen(lv_timer_t *t)
{
    if (!s.audio_on || !s.buf) {
        return;
    }
    int got = 0;
    while (tab5_audio_mic_available(&s.mic) >= N_FFT) {      /* keep only the newest block */
        got = tab5_audio_mic_read(&s.mic, s.buf, N_FFT, 0);
    }
    if (got < N_FFT) {
        return;
    }
    float rms = tab5_audio_rms_dbfs(s.buf, N_FFT);
    if (tab5_audio_spectrum(s.buf, N_FFT, s.spec) != ESP_OK) {
        return;
    }
    float db;
    float hz = tab5_audio_peak_hz(s.spec, N_FFT, TAB5_AUDIO_RATE, 80.0f, &db);
    if (db > -60.0f) {
        lv_label_set_text_fmt(s.hear_label, "Microphones hear: %d Hz at %d dB (level %d dB)%s",
                              (int)lrintf(hz), (int)lrintf(db), (int)lrintf(rms),
                              tab5_audio_is_injected() ? "  [TEST INPUT]" : "");
    } else {
        lv_label_set_text_fmt(s.hear_label, "Microphones hear: quiet (level %d dB)%s", (int)lrintf(rms),
                              tab5_audio_is_injected() ? "  [TEST INPUT]" : "");
    }
}

static lv_obj_t *key(lv_obj_t *parent, int x, int y, int w, int h, bool black, int midi)
{
    lv_obj_t *k = lv_obj_create(parent);
    lv_obj_remove_style_all(k);
    lv_obj_set_size(k, w, h);
    lv_obj_set_pos(k, x, y);
    lv_obj_set_style_bg_opa(k, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(k, black ? lv_color_hex(0x1a1a1a) : lv_color_hex(0xf2f2f2), 0);
    lv_obj_set_style_bg_color(k, lv_color_hex(0x4fc3f7), LV_STATE_PRESSED);
    lv_obj_set_style_border_width(k, 2, 0);
    lv_obj_set_style_border_color(k, lv_color_hex(0x444444), 0);
    lv_obj_set_style_radius(k, 6, 0);
    lv_obj_add_flag(k, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(k, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(k, key_pressed, LV_EVENT_PRESSED, (void *)(intptr_t)midi);
    return k;
}

static void pad_start(lv_obj_t *screen)
{
    memset(&s, 0, sizeof(s));
    lv_obj_update_layout(screen);
    int H = lv_obj_get_height(screen);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);

    /* volume */
    s.vol_label = lv_label_create(screen);
    lv_obj_set_style_text_font(s.vol_label, &lv_font_montserrat_28, 0);
    lv_obj_set_pos(s.vol_label, 20, 20);
    lv_obj_t *sl = lv_slider_create(screen);
    lv_slider_set_range(sl, 0, 100);
    lv_slider_set_value(sl, tab5_audio_get_volume(), LV_ANIM_OFF);
    lv_obj_set_size(sl, 440, 30);
    lv_obj_set_pos(sl, 250, 26);
    lv_obj_set_ext_click_area(sl, 20);
    lv_obj_add_event_cb(sl, vol_changed, LV_EVENT_VALUE_CHANGED, NULL);
    lv_label_set_text_fmt(s.vol_label, "Volume %d", tab5_audio_get_volume());

    /* waveform choice */
    static const char *waves[] = { "Sine", "Square", "Triangle", "Saw", "" };
    s.wave_btns = lv_buttonmatrix_create(screen);
    lv_buttonmatrix_set_map(s.wave_btns, waves);
    lv_buttonmatrix_set_button_ctrl_all(s.wave_btns, LV_BUTTONMATRIX_CTRL_CHECKABLE);
    lv_buttonmatrix_set_one_checked(s.wave_btns, true);
    lv_buttonmatrix_set_button_ctrl(s.wave_btns, 0, LV_BUTTONMATRIX_CTRL_CHECKED);
    lv_obj_set_size(s.wave_btns, 680, 90);
    lv_obj_set_pos(s.wave_btns, 20, 80);
    lv_obj_add_event_cb(s.wave_btns, wave_changed, LV_EVENT_VALUE_CHANGED, NULL);

    /* piano: 11 white keys C4..F5, black keys on top */
    const int white[] = { 60, 62, 64, 65, 67, 69, 71, 72, 74, 76, 77 };
    const int nw = 11, kw = 680 / nw, ky = 190, kh = 460;
    for (int i = 0; i < nw; i++) {
        lv_obj_t *k = key(screen, 20 + i * kw, ky, kw - 2, kh, false, white[i]);
        if (white[i] % 12 == 0) {                          /* label the Cs */
            lv_obj_t *l = lv_label_create(k);
            lv_label_set_text(l, white[i] == 60 ? "C4" : "C5");
            lv_obj_set_style_text_color(l, lv_color_hex(0x555555), 0);
            lv_obj_align(l, LV_ALIGN_BOTTOM_MID, 0, -12);
        }
    }
    for (int i = 0; i < nw - 1; i++) {
        int n = white[i] % 12;
        if (n == 4 || n == 11) {                           /* no black key after E and B */
            continue;
        }
        key(screen, 20 + (i + 1) * kw - kw / 3, ky, (kw * 2) / 3, kh * 3 / 5, true, white[i] + 1);
    }

    /* sound effects: 2 rows of 4 */
    int fy = ky + kh + 30;
    lv_obj_t *l = lv_label_create(screen);
    lv_obj_set_style_text_font(l, &lv_font_montserrat_24, 0);
    lv_label_set_text(l, "Sound effects");
    lv_obj_set_pos(l, 20, fy);
    int bw = 680 / 4, bh = 100;
    for (int i = 0; i < 8; i++) {
        lv_obj_t *b = lv_button_create(screen);
        lv_obj_set_size(b, bw - 10, bh);
        lv_obj_set_pos(b, 20 + (i % 4) * bw, fy + 40 + (i / 4) * (bh + 10));
        lv_obj_add_event_cb(b, fx_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        lv_obj_t *bl = lv_label_create(b);
        lv_label_set_text(bl, FX[i].name);
        lv_obj_center(bl);
    }
    int sy = fy + 40 + 2 * (bh + 10) + 10;
    lv_obj_t *stop = lv_button_create(screen);
    lv_obj_set_size(stop, 200, 70);
    lv_obj_set_pos(stop, 20, sy);
    lv_obj_set_style_bg_color(stop, lv_color_hex(0x455a64), 0);
    lv_obj_add_event_cb(stop, stop_clicked, LV_EVENT_CLICKED, NULL);
    lv_obj_t *stl = lv_label_create(stop);
    lv_label_set_text(stl, LV_SYMBOL_STOP "  Silence");
    lv_obj_center(stl);

    s.hear_label = lv_label_create(screen);
    lv_obj_set_style_text_font(s.hear_label, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(s.hear_label, lv_color_hex(0x9aa5b1), 0);
    lv_label_set_long_mode(s.hear_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s.hear_label, 680);
    lv_label_set_text(s.hear_label, "Microphones hear: ...");
    lv_obj_set_pos(s.hear_label, 20, sy + 85 < H - 60 ? sy + 85 : H - 60);

    s.buf = heap_caps_malloc(N_FFT * 2, MALLOC_CAP_SPIRAM);
    s.spec = heap_caps_malloc(N_FFT / 2 * sizeof(float), MALLOC_CAP_SPIRAM);
    if (tab5_audio_start() == ESP_OK) {
        s.audio_on = true;
        tab5_audio_mic_begin(&s.mic);
    } else {
        lv_label_set_text(s.hear_label, "Audio did not start (see the log)");
        ESP_LOGE(TAG, "tab5_audio_start failed");
    }
    s.timer = lv_timer_create(listen, 200, NULL);
}

static void pad_stop(void)
{
    tab5_lock(-1);
    lv_timer_delete(s.timer);
    tab5_unlock();
    if (s.audio_on) {
        tab5_audio_stop();         /* our sounds are short; the last user's stop silences everything */
    }
    heap_caps_free(s.buf);
    heap_caps_free(s.spec);
}

TAB5_DEMO(tone_pad,
          .title = "Tone Pad",
          .description = "Touch piano and sound effects on the speaker.",
          .icon = LV_SYMBOL_KEYBOARD,
          .order = 40,
          .group = "Start here",
          .start = pad_start,
          .stop = pad_stop);
