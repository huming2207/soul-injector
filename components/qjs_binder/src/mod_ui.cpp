#include <cmath>
#include <cstring>

#include "host_priv.hpp"

#if CONFIG_SI_JS_ENABLE

// si:ui: a script's screen, made of what the probe's own screens are made of:
// a caption, a detail line or two, a progress bar, and one of four levels. A
// script can't draw anything else, so whoever writes it (a person, or a model
// over MCP) can't put up a screen the people at the bench wouldn't recognise.
//
// The screen stays until the probe has a newer one of its own (a run's next
// step), the script clears it, or its runtime ends.
namespace qjs_binder::priv
{
    static const char *const LEVEL_NAMES[] = {"normal", "attention", "error", "done"};
    static const char *const SCREEN_KEYS[] = {"caption", "detail", "level", "progress"};

    // Printable ASCII, the screen fonts' glyphs; line breaks are counted apart
    static bool printable(const char *text, size_t len, size_t *breaks)
    {
        *breaks = 0;
        for (size_t i = 0; i < len; i++) {
            const unsigned char c = static_cast<unsigned char>(text[i]);
            if (c == '\n') {
                *breaks += 1;
            } else if (c < 0x20 || c > 0x7e) {
                return false;
            }
        }
        return true;
    }

    // A misspelt key (title for caption, say) would otherwise go unnoticed
    static int check_keys(JSContext *ctx, JSValueConst screen)
    {
        JSPropertyEnum *keys = nullptr;
        uint32_t count = 0;
        if (JS_GetOwnPropertyNames(ctx, &keys, &count, screen, JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) < 0) {
            return -1;
        }
        int ret = 0;
        for (uint32_t i = 0; i < count && ret == 0; i++) {
            const char *key = JS_AtomToCString(ctx, keys[i].atom);
            if (key == nullptr) {
                ret = -1;
                break;
            }
            bool known = false;
            for (const char *name : SCREEN_KEYS) {
                known = known || strcmp(key, name) == 0;
            }
            if (!known) {
                JS_ThrowTypeError(ctx, "ui.show: no '%s'; a screen has caption, detail, level and progress", key);
                ret = -1;
            }
            JS_FreeCString(ctx, key);
        }
        JS_FreePropertyEnum(ctx, keys, count);
        return ret;
    }

    // screen[key] as text: nullptr with an exception pending when it isn't
    // one that fits. A missing optional one is "".
    static const char *read_text(JSContext *ctx, JSValueConst screen, const char *key, bool required, size_t max,
                                 size_t newlines)
    {
        JSValue v = JS_GetPropertyStr(ctx, screen, key);
        if (JS_IsException(v)) {
            return nullptr;
        }
        if (JS_IsUndefined(v) && !required) {
            v = JS_NewString(ctx, ""); // freed as any other text is
            if (JS_IsException(v)) {
                return nullptr;
            }
        }
        if (!JS_IsString(v)) {
            JS_FreeValue(ctx, v);
            JS_ThrowTypeError(ctx, "ui.show: %s must be a string", key);
            return nullptr;
        }
        size_t len = 0;
        const char *text = JS_ToCStringLen(ctx, &len, v);
        JS_FreeValue(ctx, v);
        if (text == nullptr) {
            return nullptr;
        }
        size_t breaks = 0;
        const bool shown = printable(text, len, &breaks);
        if (required && len == 0) {
            JS_ThrowRangeError(ctx, "ui.show: %s is empty", key);
        } else if (len > max) {
            JS_ThrowRangeError(ctx, "ui.show: %s is %u bytes, at most %u", key, static_cast<unsigned>(len),
                               static_cast<unsigned>(max));
        } else if (!shown) {
            JS_ThrowRangeError(ctx, "ui.show: %s has a character the screen can't show (printable ASCII only)", key);
        } else if (breaks > newlines) {
            JS_ThrowRangeError(ctx, newlines == 0 ? "ui.show: %s must be one line" : "ui.show: %s has more than two lines",
                               key);
        } else {
            return text;
        }
        JS_FreeCString(ctx, text);
        return nullptr;
    }

    static int read_level(JSContext *ctx, JSValueConst screen, ui_level *level)
    {
        JSValue v = JS_GetPropertyStr(ctx, screen, "level");
        if (JS_IsException(v)) {
            return -1;
        }
        *level = ui_level::normal;
        if (JS_IsUndefined(v)) {
            return 0;
        }
        const char *name = JS_IsString(v) ? JS_ToCString(ctx, v) : nullptr;
        JS_FreeValue(ctx, v);
        int ret = -1;
        for (size_t i = 0; name != nullptr && i < sizeof(LEVEL_NAMES) / sizeof(LEVEL_NAMES[0]); i++) {
            if (strcmp(name, LEVEL_NAMES[i]) == 0) {
                *level = static_cast<ui_level>(i);
                ret = 0;
            }
        }
        if (ret != 0 && !JS_HasException(ctx)) {
            JS_ThrowRangeError(ctx, "ui.show: level is 'normal', 'attention', 'error' or 'done'");
        }
        JS_FreeCString(ctx, name);
        return ret;
    }

    // 0 to 100, rounded; -1 when absent (no bar)
    static int read_percent(JSContext *ctx, JSValueConst v, const char *what, int8_t *percent)
    {
        *percent = -1;
        if (JS_IsUndefined(v)) {
            return 0;
        }
        double value = 0;
        if (!JS_IsNumber(v) || JS_ToFloat64(ctx, &value, v)) {
            JS_ThrowTypeError(ctx, "%s: progress must be a number, 0 to 100", what);
            return -1;
        }
        if (!(value >= 0 && value <= 100)) { // NaN fails both
            JS_ThrowRangeError(ctx, "%s: progress must be 0 to 100", what);
            return -1;
        }
        *percent = static_cast<int8_t>(lround(value));
        return 0;
    }

    static JSValue js_show(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv)
    {
        JSValueConst screen = argc > 0 ? argv[0] : JS_UNDEFINED;
        if (!JS_IsObject(screen)) {
            return JS_ThrowTypeError(ctx, "ui.show takes { caption, detail?, level?, progress? }");
        }
        if (check_keys(ctx, screen)) {
            return JS_EXCEPTION;
        }
        ui_screen s = {};
        if (read_level(ctx, screen, &s.level)) {
            return JS_EXCEPTION;
        }
        JSValue progress = JS_GetPropertyStr(ctx, screen, "progress");
        if (JS_IsException(progress)) {
            return JS_EXCEPTION;
        }
        int bad = read_percent(ctx, progress, "ui.show", &s.progress);
        JS_FreeValue(ctx, progress);
        if (bad) {
            return JS_EXCEPTION;
        }
        s.caption = read_text(ctx, screen, "caption", true, UI_CAPTION_MAX, 0);
        if (s.caption == nullptr) {
            return JS_EXCEPTION;
        }
        s.detail = read_text(ctx, screen, "detail", false, UI_DETAIL_MAX, 1);
        if (s.detail == nullptr) {
            JS_FreeCString(ctx, s.caption);
            return JS_EXCEPTION;
        }

        // The screen measures the text with its fonts; nothing is drawn here
        char why[96] = {};
        const bool shown = g.ui == nullptr || g.ui->show(s, why, sizeof(why));
        JS_FreeCString(ctx, s.caption);
        JS_FreeCString(ctx, s.detail);
        if (!shown) {
            return JS_ThrowRangeError(ctx, "ui.show: %s", why);
        }
        return JS_UNDEFINED;
    }

    static JSValue js_progress(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv)
    {
        int8_t percent = -1;
        JSValueConst v = argc > 0 ? argv[0] : JS_UNDEFINED;
        if (JS_IsUndefined(v)) {
            return JS_ThrowTypeError(ctx, "ui.progress: progress must be a number, 0 to 100");
        }
        if (read_percent(ctx, v, "ui.progress", &percent)) {
            return JS_EXCEPTION;
        }
        if (g.ui != nullptr) {
            g.ui->progress(percent);
        }
        return JS_UNDEFINED;
    }

    static JSValue js_clear(JSContext *, JSValueConst, int, JSValueConst *)
    {
        ui_release();
        return JS_UNDEFINED;
    }

    void ui_release()
    {
        if (g.ui != nullptr) {
            g.ui->clear();
        }
    }

    static const JSCFunctionListEntry ui_funcs[] = {
        JS_CFUNC_DEF("show", 1, js_show),
        JS_CFUNC_DEF("progress", 1, js_progress),
        JS_CFUNC_DEF("clear", 0, js_clear),
    };
    static constexpr int UI_FUNCS = sizeof(ui_funcs) / sizeof(ui_funcs[0]);

    static int ui_module_init(JSContext *ctx, JSModuleDef *m)
    {
        return JS_SetModuleExportList(ctx, m, ui_funcs, UI_FUNCS);
    }

    bool init_ui_module(JSContext *ctx)
    {
        JSModuleDef *m = JS_NewCModule(ctx, "si:ui", ui_module_init);
        return m != nullptr && JS_AddModuleExportList(ctx, m, ui_funcs, UI_FUNCS) == 0;
    }

    bool add_ui_global(JSContext *ctx, JSValueConst global)
    {
        JSValue o = JS_NewObject(ctx);
        if (JS_IsException(o) || JS_SetPropertyFunctionList(ctx, o, ui_funcs, UI_FUNCS) < 0) {
            JS_FreeValue(ctx, o);
            return false;
        }
        return JS_SetPropertyStr(ctx, global, "ui", o) >= 0;
    }
} // namespace qjs_binder::priv

#endif
