#include "lua/api.h"
#include "lua/helpers.h"

#include "config/config.h"
#include "config/internal.h"
#include "config/vm.h"
#include "env_reexec.h"
#include "instance.h"
#include "scene.h"
#include "server/server.h"
#include "server/ui.h"
#include "server/wl_seat.h"
#include "server/wp_relative_pointer.h"
#include "timer.h"
#include "util/alloc.h"
#include "util/box.h"
#include "util/keycodes.h"
#include "util/log.h"
#include "util/prelude.h"
#include "util/str.h"
#include "wrap.h"
#include <fcntl.h>
#include <luajit-2.1/lauxlib.h>
#include <luajit-2.1/lua.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>
#include <yyjson.h>

/*
 * Lua interop code can be a bit obtuse due to working with the stack. The code in this file follows
 * a few conventions:
 *
 *  1. Each Lua API function should be split into 3 sections, each labeled with a comment:
 *
 *       a. Prologue: retrieve and validate arguments, ensure stack ends with last argument
 *       b. Body: perform the actual operation
 *       c. Epilogue: push return values to the stack and end the function
 *
 *     Some notes:
 *
 *       - Return values may be pushed to the stack during the body, but this should be noted in the
 *         epilogue comment.
 *       - If the prologue and/or body are not present, their comments can be omitted.
 *       - If there are any number of arguments, lua_settop() should be called to ensure the stack
 *         size is correct, even if the stack is not used later in the function. This ensures that
 *         the check will be present if the function is later modified to make use of the stack.
 *
 *  2. Calls to lua_* functions which modify the stack should be postfixed with a comment stating
 *     the current stack top.
 *
 *        - In some cases, the stack top is irrelevant or obvious (i.e. after calls to lua_settop or
 *          when pushing arguments at the end of a function). When this happens, there's no need to
 *          write a comment noting the stack top.
 *
 *  3. Constant stack indices should be used wherever possible and labelled with an associated
 *     constant value at the start of the function (ARG_*, IDX_*).
 *
 * You should also attempt to follow some of these conventions (stack top comments, constant stack
 * indices) in the Lua interop code present in other files.
 */

static const struct {
    const unsigned char *data;
    size_t size;
    const char *name;
} EMBEDDED_LUA[] = {
    {luaJIT_BC_api, luaJIT_BC_api_SIZE, "waywall"},
    {luaJIT_BC_helpers, luaJIT_BC_helpers_SIZE, "waywall.helpers"},
};

static constexpr int DEFAULT_DEPTH = 0;

static constexpr char METATABLE_IMAGE[] = "waywall.image";
static constexpr char METATABLE_MIRROR[] = "waywall.mirror";
static constexpr char METATABLE_TEXT[] = "waywall.text";

#define STARTUP_ERRMSG(function) function " cannot be called during startup"
#define CHECK_OBJECT(object)                                                                       \
    if (!(object)) {                                                                               \
        return luaL_error(L, "object method was called as a function");                            \
    } else if (!*(object)) {                                                                       \
        return luaL_error(L, "object already closed");                                             \
    }

struct waker_sleep {
    struct ww_timer_entry *timer;
    struct config_vm_waker *vm;
};

static int
object_get_depth(lua_State *L) {
    struct scene_object **object = lua_touserdata(L, 1);
    CHECK_OBJECT(object);

    lua_pushinteger(L, scene_object_get_depth(*object));
    return 1;
}

static int
object_set_depth(lua_State *L) {
    struct scene_object **object = lua_touserdata(L, 1);
    CHECK_OBJECT(object);

    int depth = luaL_checkint(L, 2);

    scene_object_set_depth(*object, depth);
    return 0;
}

static int
image_close(lua_State *L) {
    struct scene_image **image = lua_touserdata(L, 1);
    CHECK_OBJECT(image);

    scene_object_destroy((struct scene_object *)*image);
    *image = nullptr;

    return 0;
}

static int
image_index(lua_State *L) {
    const char *key = luaL_checkstring(L, 2);

    if (strcmp(key, "close") == 0) {
        lua_pushcfunction(L, image_close);
    } else if (strcmp(key, "get_depth") == 0) {
        lua_pushcfunction(L, object_get_depth);
    } else if (strcmp(key, "set_depth") == 0) {
        lua_pushcfunction(L, object_set_depth);
    } else {
        lua_pushnil(L);
    }

    return 1;
}

static int
image_gc(lua_State *L) {
    struct scene_image **image = lua_touserdata(L, 1);

    if (*image) {
        scene_object_destroy((struct scene_object *)*image);
    }
    *image = nullptr;

    return 0;
}

static int
mirror_close(lua_State *L) {
    struct scene_mirror **mirror = lua_touserdata(L, 1);
    CHECK_OBJECT(mirror);

    scene_object_destroy((struct scene_object *)*mirror);
    *mirror = nullptr;

    return 0;
}

static int
mirror_index(lua_State *L) {
    const char *key = luaL_checkstring(L, 2);

    if (strcmp(key, "close") == 0) {
        lua_pushcfunction(L, mirror_close);
    } else if (strcmp(key, "get_depth") == 0) {
        lua_pushcfunction(L, object_get_depth);
    } else if (strcmp(key, "set_depth") == 0) {
        lua_pushcfunction(L, object_set_depth);
    } else {
        lua_pushnil(L);
    }

    return 1;
}

static int
mirror_gc(lua_State *L) {
    struct scene_mirror **mirror = lua_touserdata(L, 1);

    if (*mirror) {
        scene_object_destroy((struct scene_object *)*mirror);
    }
    *mirror = nullptr;

    return 0;
}

static int
text_close(lua_State *L) {
    struct scene_text **text = lua_touserdata(L, 1);
    CHECK_OBJECT(text);

    scene_object_destroy((struct scene_object *)*text);
    *text = nullptr;

    return 0;
}

static int
text_index(lua_State *L) {
    const char *key = luaL_checkstring(L, 2);

    if (strcmp(key, "close") == 0) {
        lua_pushcfunction(L, text_close);
    } else if (strcmp(key, "get_depth") == 0) {
        lua_pushcfunction(L, object_get_depth);
    } else if (strcmp(key, "set_depth") == 0) {
        lua_pushcfunction(L, object_set_depth);
    } else {
        lua_pushnil(L);
    }

    return 1;
}

static int
text_gc(lua_State *L) {
    struct scene_text **text = lua_touserdata(L, 1);

    if (*text) {
        scene_object_destroy((struct scene_object *)*text);
    }
    *text = nullptr;

    return 0;
}

static void
waker_sleep_vm_destroy(struct config_vm_waker *vm_waker, void *data) {
    struct waker_sleep *waker = data;

    if (waker->timer) {
        ww_timer_entry_destroy(waker->timer);
    }

    free(waker);
}

static void
waker_sleep_timer_destroy(void *data) {
    struct waker_sleep *waker = data;

    // This function is called if the timer entry is destroyed (which should only happen if the
    // global timer manager is destroyed.)
    //
    // Remove the reference to the timer entry so that when the VM attempts to destroy the waker
    // we do not attempt to destroy the timer entry a 2nd time.
    waker->timer = nullptr;
}

static void
waker_sleep_timer_fire(void *data) {
    struct waker_sleep *waker = data;

    config_vm_resume(waker->vm);
}

static int
unmarshal_box(lua_State *L, struct box *out) {
    const struct {
        const char *key;
        int32_t *out;
    } pairs[] = {
        {"x", &out->x},
        {"y", &out->y},
        {"w", &out->width},
        {"h", &out->height},
    };

    for (size_t i = 0; i < STATIC_ARRLEN(pairs); i++) {
        lua_pushstring(L, pairs[i].key); // stack: n+2
        lua_rawget(L, -2);               // stack: n+2

        if (lua_type(L, -1) != LUA_TNUMBER) {
            return luaL_error(L, "expected '%s' to be a number, got '%s'", pairs[i].key,
                              luaL_typename(L, -1));
        }

        int x = lua_tointeger(L, -1);
        if (x < 0) {
            return luaL_error(L, "expected '%s' to be positive", pairs[i].key);
        }

        *pairs[i].out = x;
        lua_pop(L, 1); // stack: n+1
    }

    return 0;
}

static int
unmarshal_box_key(lua_State *L, const char *key, struct box *out) {
    lua_pushstring(L, key); // stack: n+1
    lua_rawget(L, -2);      // stack: n+1

    if (lua_type(L, -1) != LUA_TTABLE) {
        return luaL_error(L, "expected '%s' to be a table, got '%s'", key, luaL_typename(L, -1));
    }

    unmarshal_box(L, out);

    lua_pop(L, 1); // stack: n

    return 0;
}

static int
unmarshal_color(lua_State *L, const char *key, float rgba[static 4]) {
    lua_pushstring(L, key); // stack: n+1
    lua_rawget(L, -2);      // stack: n+1

    if (lua_type(L, -1) != LUA_TSTRING) {
        return luaL_error(L, "expected '%s' to be a string, got '%s'", key, luaL_typename(L, -1));
    }

    const char *value = lua_tostring(L, -1);

    uint8_t u8_rgba[4] = {};
    if (config_parse_hex(u8_rgba, value) != 0) {
        return luaL_error(L, "expected '%s' to be a valid hex color ('%s')", key, value);
    }

    rgba[0] = (float)u8_rgba[0] / UINT8_MAX;
    rgba[1] = (float)u8_rgba[1] / UINT8_MAX;
    rgba[2] = (float)u8_rgba[2] / UINT8_MAX;
    rgba[3] = (float)u8_rgba[3] / UINT8_MAX;

    lua_pop(L, 1); // stack: n

    return 0;
}

static int
l_active_res(lua_State *L) {
    // Prologue
    struct config_vm *vm = config_vm_from(L);
    struct wrap *wrap = config_vm_get_wrap(vm);
    if (!wrap) {
        return luaL_error(L, STARTUP_ERRMSG("active_res"));
    }

    // Epilogue
    lua_pushinteger(L, wrap->active_res.w);
    lua_pushinteger(L, wrap->active_res.h);
    return 2;
}

static int
l_current_time(lua_State *L) {
    // Body
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    uint32_t time = (uint32_t)((uint64_t)now.tv_sec * 1000 + (uint64_t)now.tv_nsec / 1000000);

    // Epilogue
    lua_pushinteger(L, time);
    return 1;
}

static int
l_exec(lua_State *L) {
    static constexpr int ARG_COMMAND = 1;

    // Prologue
    struct config_vm *vm = config_vm_from(L);
    struct wrap *wrap = config_vm_get_wrap(vm);
    if (!wrap) {
        return luaL_error(L, STARTUP_ERRMSG("exec"));
    }

    const char *lua_str = luaL_checkstring(L, ARG_COMMAND);

    lua_settop(L, ARG_COMMAND);

    // Body
    struct strs cmd = str_split(str_from(lua_str), ' ');
    wrap_lua_exec(wrap, cmd);
    strs_free(cmd);

    // Epilogue
    return 0;
}

static int
l_floating_shown(lua_State *L) {
    // Prologue
    struct config_vm *vm = config_vm_from(L);
    struct wrap *wrap = config_vm_get_wrap(vm);
    if (!wrap) {
        return luaL_error(L, STARTUP_ERRMSG("floating_shown"));
    }

    // Epilogue
    lua_pushboolean(L, wrap->floating.visible);
    return 1;
}

static int
l_image(lua_State *L) {
    static constexpr int ARG_PATH = 1;
    static constexpr int ARG_OPTIONS = 2;

    // Prologue
    struct config_vm *vm = config_vm_from(L);
    struct wrap *wrap = config_vm_get_wrap(vm);
    if (!wrap) {
        return luaL_error(L, STARTUP_ERRMSG("image"));
    }

    const char *path = luaL_checkstring(L, ARG_PATH);
    luaL_checktype(L, ARG_OPTIONS, LUA_TTABLE);
    lua_settop(L, ARG_OPTIONS);

    struct scene_image_options options = {};
    unmarshal_box_key(L, "dst", &options.dst);

    lua_pushstring(L, "shader");
    lua_rawget(L, ARG_OPTIONS);
    if (lua_type(L, -1) == LUA_TSTRING) {
        options.shader_name = ww_strdup(lua_tostring(L, -1));
    }
    lua_pop(L, 1);

    lua_pushstring(L, "depth");
    lua_rawget(L, ARG_OPTIONS);
    if (lua_type(L, -1) == LUA_TNUMBER) {
        options.depth = lua_tointeger(L, -1);
    } else {
        options.depth = DEFAULT_DEPTH;
    }
    lua_pop(L, 1);

    // Body
    struct scene_image **image = lua_newuserdata(L, sizeof(*image));
    check_alloc(image);

    luaL_getmetatable(L, METATABLE_IMAGE);
    lua_setmetatable(L, -2);

    *image = scene_add_image(wrap->scene, &options, path);
    free(options.shader_name);
    if (!*image) {
        return luaL_error(L, "failed to create image from PNG at '%s'", path);
    }

    // Epilogue. The userdata (image) was already pushed to the stack by the above code.
    return 1;
}

static int
l_mirror(lua_State *L) {
    static constexpr int ARG_OPTIONS = 1;

    // Prologue
    struct config_vm *vm = config_vm_from(L);
    struct wrap *wrap = config_vm_get_wrap(vm);
    if (!wrap) {
        return luaL_error(L, STARTUP_ERRMSG("mirror"));
    }

    luaL_checktype(L, ARG_OPTIONS, LUA_TTABLE);
    lua_settop(L, ARG_OPTIONS);

    struct scene_mirror_options options = {};

    unmarshal_box_key(L, "src", &options.src);
    unmarshal_box_key(L, "dst", &options.dst);

    lua_pushstring(L, "shader");
    lua_rawget(L, ARG_OPTIONS);
    if (lua_type(L, -1) == LUA_TSTRING) {
        options.shader_name = ww_strdup(lua_tostring(L, -1));
    }
    lua_pop(L, 1);

    lua_pushstring(L, "depth");
    lua_rawget(L, ARG_OPTIONS);
    if (lua_type(L, -1) == LUA_TNUMBER) {
        options.depth = lua_tointeger(L, -1);
    } else {
        options.depth = DEFAULT_DEPTH;
    }
    lua_pop(L, 1);

    lua_pushstring(L, "color_key"); // stack: 2
    lua_rawget(L, ARG_OPTIONS);     // stack: 2

    if (lua_type(L, -1) == LUA_TTABLE) {
        unmarshal_color(L, "input", options.src_rgba);
        unmarshal_color(L, "output", options.dst_rgba);
    }
    lua_pop(L, 1); // stack: 1

    // Body
    struct scene_mirror **mirror = lua_newuserdata(L, sizeof(*mirror));
    check_alloc(mirror);

    luaL_getmetatable(L, METATABLE_MIRROR);
    lua_setmetatable(L, -2);

    *mirror = scene_add_mirror(wrap->scene, &options);
    free(options.shader_name);
    if (!*mirror) {
        return luaL_error(L, "failed to create mirror");
    }

    // Epilogue. The userdata (mirror) was already pushed to the stack by the above code.
    return 1;
}

static int
l_press_key(lua_State *L) {
    static constexpr int ARG_KEYNAME = 1;

    // Prologue
    struct config_vm *vm = config_vm_from(L);
    struct wrap *wrap = config_vm_get_wrap(vm);
    if (!wrap) {
        return luaL_error(L, STARTUP_ERRMSG("press_key"));
    }

    const char *key = luaL_checkstring(L, ARG_KEYNAME);

    lua_settop(L, ARG_KEYNAME);

    // Body. Determine which keycode to send to the Minecraft instance.
    uint32_t keycode = KEY_UNKNOWN;
    for (size_t i = 0; i < STATIC_ARRLEN(util_keycodes); i++) {
        if (strcasecmp(util_keycodes[i].name, key) == 0) {
            keycode = util_keycodes[i].value;
            break;
        }
    }
    if (keycode == KEY_UNKNOWN) {
        return luaL_error(L, "unknown key %s", key);
    }

    wrap_lua_press_key(wrap, keycode);

    // Epilogue
    return 0;
}

static int
l_get_key(lua_State *L) {
    static constexpr int ARG_KEYNAME = 1;

    // Prologue
    struct config_vm *vm = config_vm_from(L);
    struct wrap *wrap = config_vm_get_wrap(vm);
    if (!wrap) {
        return luaL_error(L, STARTUP_ERRMSG("get_key"));
    }

    const char *key = luaL_checkstring(L, ARG_KEYNAME);

    lua_settop(L, 0);

    // Body
    uint32_t keycode = KEY_UNKNOWN;
    for (size_t i = 0; i < STATIC_ARRLEN(util_keycodes); i++) {
        if (strcasecmp(util_keycodes[i].name, key) == 0) {
            keycode = util_keycodes[i].value;
            break;
        }
    }
    if (keycode == KEY_UNKNOWN) {
        return luaL_error(L, "unknown key %s", key);
    }

    bool found = false;
    for (ssize_t i = 0; i < wrap->server->seat->keyboard.pressed.len; i++) {
        if (wrap->server->seat->keyboard.pressed.data[i] != keycode) {
            continue;
        }

        found = true;
        break;
    }

    // Epilogue
    lua_pushboolean(L, found);
    return 1;
}

static int
l_profile(lua_State *L) {
    // Prologue
    struct config_vm *vm = config_vm_from(L);
    lua_settop(L, 0);

    // Epilogue
    if (vm->profile) {
        lua_pushstring(L, vm->profile);
    } else {
        lua_pushnil(L);
    }
    return 1;
}

static int
l_set_keymap(lua_State *L) {
    static constexpr int ARG_KEYMAP = 1;
    static constexpr int IDX_VALUE = 2;

    // Prologue
    struct config_vm *vm = config_vm_from(L);
    struct wrap *wrap = config_vm_get_wrap(vm);
    if (!wrap) {
        return luaL_error(L, STARTUP_ERRMSG("set_keymap"));
    }

    luaL_argcheck(L, lua_istable(L, ARG_KEYMAP), ARG_KEYMAP, "expected table");

    lua_settop(L, ARG_KEYMAP);

    // Body. Construct an instance of xkb_rule_names from the provided options table.
    struct xkb_rule_names rule_names = {};

    const struct {
        const char *key;
        const char **value;
    } mappings[] = {
        {"layout", &rule_names.layout},   {"model", &rule_names.model},
        {"rules", &rule_names.rules},     {"variant", &rule_names.variant},
        {"options", &rule_names.options},
    };

    for (size_t i = 0; i < STATIC_ARRLEN(mappings); i++) {
        lua_pushstring(L, mappings[i].key); // stack: ARG_KEYMAP + 1
        lua_rawget(L, ARG_KEYMAP);          // stack: ARG_KEYMAP + 1 (IDX_VALUE)

        switch (lua_type(L, IDX_VALUE)) {
        case LUA_TSTRING: {
            const char *value_str = lua_tostring(L, IDX_VALUE);
            *mappings[i].value = value_str;
            break;
        }
        case LUA_TNIL:
            break;
        default:
            return luaL_error(L, "expected '%s' to be of type 'string' or 'nil', was '%s'",
                              mappings[i].key, luaL_typename(L, IDX_VALUE));
        }

        lua_pop(L, 1); // stack: ARG_KEYMAP
    }

    server_seat_lua_set_keymap(wrap->server->seat, &rule_names);

    // Epilogue
    return 0;
}

static int
l_set_remaps(lua_State *L) {
    static constexpr int ARG_REMAPS = 1;
    static constexpr int IDX_REMAP_KEY = 2;
    static constexpr int IDX_REMAP_VAL = 3;

    // Prologue
    struct config_vm *vm = config_vm_from(L);
    struct wrap *wrap = config_vm_get_wrap(vm);
    if (!wrap) {
        return luaL_error(L, STARTUP_ERRMSG("set_remaps"));
    }

    luaL_argcheck(L, lua_istable(L, ARG_REMAPS), ARG_REMAPS, "expected table");

    lua_settop(L, ARG_REMAPS);

    // Body.
    // A lot of this code is duplicated from process_config_input_remaps and
    // server_seat_config_create, which probably isn't ideal.
    struct config_remaps remaps = {};

    // stack state
    // 1 (ARG_REMAPS)     : remaps
    ww_assert(lua_gettop(L) == ARG_REMAPS);

    lua_pushnil(L); // stack: 2 (IDX_REMAP_KEY)
    while (lua_next(L, ARG_REMAPS)) {
        // stack state
        // 3 (IDX_REMAP_VAL)  : remaps[key] (should be a string)
        // 2 (IDX_REMAP_KEY)  : key (should be a string)
        // 1 (IDX_REMAPS)     : remaps

        if (!lua_isstring(L, IDX_REMAP_KEY)) {
            if (remaps.data) {
                free(remaps.data);
            }
            return luaL_error(L, "non-string key '%s' found in remaps table",
                              lua_tostring(L, IDX_REMAP_KEY));
        }
        if (!lua_isstring(L, IDX_REMAP_VAL)) {
            if (remaps.data) {
                free(remaps.data);
            }
            return luaL_error(L, "non-string value for key '%s' found in remaps table",
                              lua_tostring(L, IDX_REMAP_KEY));
        }

        const char *src_input = lua_tostring(L, IDX_REMAP_KEY);
        const char *dst_input = lua_tostring(L, IDX_REMAP_VAL);

        struct config_remap remap = {};
        if (config_parse_remap(src_input, dst_input, &remap) != 0) {
            if (remaps.data) {
                free(remaps.data);
            }
            return luaL_error(L, "failed to parse remap");
        }
        config_add_remap(&remaps, remap);

        // Pop the value from the top of the stack. The previous key will be left at the top of
        // the stack for the next call to `lua_next`.
        lua_pop(L, 1); // stack: 2 (IDX_REMAP_KEY)
        ww_assert(lua_gettop(L) == IDX_REMAP_KEY);
    }

    // The remaps table has been fully processed, so we can now set the remaps on the server
    // seat. It's not worth the effort to calculate how many of each kind of remap there are.
    // The number of remaps a user might reasonably have is quite small.
    struct server_seat_remaps *seat_remaps = &wrap->server->seat->config->remaps;
    seat_remaps->keys = realloc(seat_remaps->keys, remaps.count * sizeof(*seat_remaps->keys));
    if (remaps.count != 0)
        check_alloc(seat_remaps->keys);
    seat_remaps->buttons =
        realloc(seat_remaps->buttons, remaps.count * sizeof(*seat_remaps->buttons));
    if (remaps.count != 0)
        check_alloc(seat_remaps->buttons);
    seat_remaps->num_keys = 0;
    seat_remaps->num_buttons = 0;

    for (size_t i = 0; i < remaps.count; i++) {
        struct config_remap *remap = &remaps.data[i];

        struct server_seat_remap *dst = nullptr;
        switch (remap->src_type) {
        case CONFIG_REMAP_BUTTON:
            dst = &seat_remaps->buttons[seat_remaps->num_buttons++];
            break;
        case CONFIG_REMAP_KEY:
            dst = &seat_remaps->keys[seat_remaps->num_keys++];
            break;
        default:
            ww_unreachable();
        }

        dst->dst = remap->dst_data;
        dst->src = remap->src_data;
        dst->type = remap->dst_type;
    }

    if (remaps.data) {
        free(remaps.data);
    }

    // Epilogue
    return 0;
}

static int
l_set_resolution(lua_State *L) {
    static constexpr int ARG_WIDTH = 1;
    static constexpr int ARG_HEIGHT = 2;

    // Prologue
    struct config_vm *vm = config_vm_from(L);
    struct wrap *wrap = config_vm_get_wrap(vm);
    if (!wrap) {
        return luaL_error(L, STARTUP_ERRMSG("set_resolution"));
    }

    int32_t width = luaL_checkint(L, ARG_WIDTH);
    int32_t height = luaL_checkint(L, ARG_HEIGHT);

    luaL_argcheck(L, width >= 0, ARG_WIDTH, "width must be non-negative");
    luaL_argcheck(L, height >= 0, ARG_HEIGHT, "height must be non-negative");

    lua_settop(L, ARG_HEIGHT);

    // Body
    bool ok = wrap_lua_set_res(wrap, width, height) == 0;
    if (!ok) {
        return luaL_error(L, "cannot set resolution");
    }

    config_vm_signal_event(vm, "resolution");

    // Epilogue
    return 0;
}

static int
l_set_sensitivity(lua_State *L) {
    static constexpr int ARG_SENS = 1;

    // Prologue
    struct config_vm *vm = config_vm_from(L);
    struct wrap *wrap = config_vm_get_wrap(vm);
    if (!wrap) {
        return luaL_error(L, STARTUP_ERRMSG("set_sensitivity"));
    }

    double sens = luaL_checknumber(L, ARG_SENS);
    luaL_argcheck(L, sens >= 0, ARG_SENS, "sensitivity must be a positive number");

    lua_settop(L, ARG_SENS);

    // Body
    if (sens == 0) {
        sens = wrap->cfg->input.sens;
    }
    server_relative_pointer_set_sens(wrap->server->relative_pointer, sens);

    // Epilogue
    return 0;
}

static int
l_set_raw_sensitivity(lua_State *L) {
    static constexpr int ARG_SENS = 1;

    // Prologue
    struct config_vm *vm = config_vm_from(L);
    struct wrap *wrap = config_vm_get_wrap(vm);
    if (!wrap) {
        return luaL_error(L, STARTUP_ERRMSG("set_raw_sensitivity"));
    }

    double sens = luaL_checknumber(L, ARG_SENS);
    luaL_argcheck(L, sens >= 0, ARG_SENS, "sensitivity must be a positive number");

    lua_settop(L, ARG_SENS);

    // Body
    if (sens == 0) {
        sens = wrap->cfg->input.raw_sens;
    }
    server_relative_pointer_set_raw_sens(wrap->server->relative_pointer, sens);

    // Epilogue
    return 0;
}

static int
l_show_floating(lua_State *L) {
    static constexpr int ARG_SHOW = 1;

    // Prologue
    struct config_vm *vm = config_vm_from(L);
    struct wrap *wrap = config_vm_get_wrap(vm);
    if (!wrap) {
        return luaL_error(L, STARTUP_ERRMSG("show_floating"));
    }

    luaL_argcheck(L, lua_type(L, ARG_SHOW) == LUA_TBOOLEAN, ARG_SHOW,
                  "visibility must be a boolean");
    bool show = lua_toboolean(L, ARG_SHOW);

    lua_settop(L, ARG_SHOW);

    // Body
    wrap_lua_show_floating(wrap, show);

    // Epilogue
    return 0;
}

static int
l_sleep(lua_State *L) {
    static constexpr int ARG_MS = 1;

    // Prologue
    struct config_vm *vm = config_vm_from(L);
    struct wrap *wrap = config_vm_get_wrap(vm);
    if (!wrap) {
        return luaL_error(L, STARTUP_ERRMSG("sleep"));
    }

    if (!config_vm_is_thread(L)) {
        // This function can only be called from within a coroutine (i.e. a keybind handler.)
        return luaL_error(L, "sleep called from invalid execution context");
    }

    int ms = luaL_checkinteger(L, ARG_MS);

    lua_settop(L, ARG_MS);

    // Body. Setup the timer for this sleep call.
    struct timespec duration = {
        .tv_sec = ms / 1000,
        .tv_nsec = (ms % 1000) * 1000000,
    };

    struct waker_sleep *waker = zalloc(1, sizeof(*waker));
    waker->timer = ww_timer_add_entry(wrap->timer, duration, waker_sleep_timer_fire,
                                      waker_sleep_timer_destroy, waker);
    if (!waker->timer) {
        free(waker);
        return luaL_error(L, "failed to prepare sleep");
    }

    waker->vm = config_vm_create_waker(L, waker_sleep_vm_destroy, waker);
    ww_assert(waker);

    // Epilogue
    return lua_yield(L, 0);
}

static int
l_spawn(lua_State *L) {
    static constexpr int IDX_FUNC = 1;

    // Prologue
    struct config_vm *vm = config_vm_from(L);
    struct wrap *wrap = config_vm_get_wrap(vm);
    if (!wrap) {
        return luaL_error(L, STARTUP_ERRMSG("sleep"));
    }

    if (lua_type(L, IDX_FUNC) != LUA_TFUNCTION) {
        return luaL_error(L, "expected a function, got '%s'", luaL_typename(L, IDX_FUNC));
    }

    size_t argc = lua_gettop(L) - IDX_FUNC;

    lua_State *coro = lua_newthread(vm->L); // stack: argc + 2
    config_vm_coro_add(coro, nullptr);

    // The function and its arguments need to be moved to the coroutine's stack, but we need to keep
    // a reference to the newly created coroutine on the stack of the caller so that the coroutine
    // is not immediately garbage collected in the event of an error.
    lua_pop(L, 1);                // stack: argc + 1
    lua_xmove(L, coro, argc + 1); // stack: 0 (coroutine: argc + 1)
    lua_pushthread(coro);         // stack: 0 (coroutine: argc + 2)
    lua_xmove(coro, L, 1);        // stack: 1 (coroutine: argc + 1)

    int ret = lua_resume(coro, argc);

    switch (ret) {
    case LUA_YIELD:
        // There needs to be a waker associated with the coroutine or else it will never be
        // resumed.
        if (config_vm_coro_get(coro)) {
            return 0;
        }

        config_vm_coro_del(coro);
        return luaL_error(L, "invalid yield from coroutine");
    case 0:
        // The coroutine finished immediately without yielding, so it can be deleted from the
        // coroutine table.
        config_vm_coro_del(coro);
        break;
    default:
        // An error occurred. The spawned coroutine is still on the stack of the coroutine which
        // called spawn so the error message will not get garbage collected.

        config_vm_coro_del(coro);
        if (lua_type(coro, -1) == LUA_TSTRING) {
            return luaL_error(L, lua_tostring(coro, -1));
        } else {
            return luaL_error(L, "unknown (%d): %s", ret, lua_tostring(coro, -1));
        }
    }

    return 0;
}

static int
l_state(lua_State *L) {
    static constexpr int IDX_STATE = 1;

    // Prologue
    struct config_vm *vm = config_vm_from(L);
    struct wrap *wrap = config_vm_get_wrap(vm);
    if (!wrap) {
        return luaL_error(L, STARTUP_ERRMSG("state"));
    }

    lua_settop(L, 0);

    // Body
    if (!wrap->instance || (wrap->instance->state_fd == -1 && wrap->instance->hermes.fd == -1)) {
        return luaL_error(L, "no state output");
    }

    static const char *screen_names[] = {
        [SCREEN_TITLE] = "title",           [SCREEN_WAITING] = "waiting",
        [SCREEN_GENERATING] = "generating", [SCREEN_PREVIEWING] = "previewing",
        [SCREEN_INWORLD] = "inworld",       [SCREEN_WALL] = "wall",
    };

    static const char *inworld_names[] = {
        [INWORLD_UNPAUSED] = "unpaused",
        [INWORLD_PAUSED] = "paused",
        [INWORLD_MENU] = "menu",
    };

    struct instance_state *state = &wrap->instance->state;

    lua_newtable(L); // stack: IDX_STATE

    lua_pushstring(L, "screen");                    // stack: IDX_STATE + 1 (key)
    lua_pushstring(L, screen_names[state->screen]); // stack: IDX_STATE + 2 (value)
    lua_rawset(L, IDX_STATE);                       // stack: IDX_STATE

    if (state->screen == SCREEN_GENERATING || state->screen == SCREEN_PREVIEWING) {
        lua_pushstring(L, "percent");            // stack: IDX_STATE + 1 (key)
        lua_pushinteger(L, state->data.percent); // stack: IDX_STATE + 2 (value)
        lua_rawset(L, IDX_STATE);                // stack: IDX_STATE
    } else if (state->screen == SCREEN_INWORLD) {
        lua_pushstring(L, "inworld");                          // stack: IDX_STATE + 1 (key)
        lua_pushstring(L, inworld_names[state->data.inworld]); // stack: IDX_STATE + 2 (value)
        lua_rawset(L, IDX_STATE);                              // stack: IDX_STATE
    }

    // Epilogue. The state table was already pushed to the stack by the above code.
    ww_assert(lua_gettop(L) == IDX_STATE);

    return 1;
}

static int
l_hermes(lua_State *L) {
    static constexpr int IDX_FUNC = 1;

    // Prologue
    struct config_vm *vm = config_vm_from(L);
    struct wrap *wrap = config_vm_get_wrap(vm);
    if (!wrap) {
        return luaL_error(L, STARTUP_ERRMSG("hermes"));
    }

    lua_settop(L, 0);

    // Body
    if (!wrap->instance || wrap->instance->hermes.fd == -1) {
        return luaL_error(L, "no hermes");
    }

    yyjson_doc *state = wrap->instance->hermes.state;

    const yyjson_val *root = state ? yyjson_doc_get_root(state) : nullptr;
    if (!yyjson_is_obj(root)) {
        return luaL_error(L, "invalid hermes state '%s'");
    }

    lua_newtable(L);

    const yyjson_val *screen = yyjson_obj_get(root, "screen");
    if (yyjson_is_obj(screen)) {
        lua_pushstring(L, "screen");
        lua_newtable(L);
        const int idx_screen = lua_gettop(L);

        const yyjson_val *class = yyjson_obj_get(screen, "class");
        if (yyjson_is_str(class)) {
            lua_pushstring(L, "class");
            lua_pushlstring(L, yyjson_get_str(class), yyjson_get_len(class));
            lua_rawset(L, idx_screen);
        }

        const yyjson_val *wfvaio = yyjson_obj_get(screen, "wfvaio");
        if (yyjson_is_str(wfvaio)) {
            lua_pushstring(L, "wfvaio");
            lua_pushlstring(L, yyjson_get_str(wfvaio), yyjson_get_len(wfvaio));
            lua_rawset(L, idx_screen);
        }

        const yyjson_val *title = yyjson_obj_get(screen, "title");
        if (yyjson_is_obj(title)) {
            lua_pushstring(L, "title");
            lua_newtable(L);
            const int idx_title = lua_gettop(L);

            const yyjson_val *text = yyjson_obj_get(title, "text");
            if (yyjson_is_str(text)) {
                lua_pushstring(L, "text");
                lua_pushlstring(L, yyjson_get_str(text), yyjson_get_len(text));
                lua_rawset(L, idx_title);
            }

            const yyjson_val *translate = yyjson_obj_get(title, "translate");
            if (yyjson_is_str(translate)) {
                lua_pushstring(L, "translate");
                lua_pushlstring(L, yyjson_get_str(translate), yyjson_get_len(translate));
                lua_rawset(L, idx_title);
            }

            lua_rawset(L, idx_screen);

        } else if (yyjson_is_str(title)) {
            lua_pushstring(L, "title");
            lua_pushlstring(L, yyjson_get_str(title), yyjson_get_len(title));
            lua_rawset(L, idx_screen);
        }

        const yyjson_val *is_pause = yyjson_obj_get(screen, "is_pause");
        if (yyjson_is_bool(is_pause)) {
            lua_pushstring(L, "is_pause");
            lua_pushboolean(L, yyjson_get_bool(is_pause));
            lua_rawset(L, idx_screen);
        }

        lua_rawset(L, IDX_FUNC);
    }

    const yyjson_val *last_world_joined = yyjson_obj_get(root, "last_world_joined");
    if (yyjson_is_obj(last_world_joined)) {
        lua_pushstring(L, "last_world_joined");
        lua_newtable(L);
        const int idx_world = lua_gettop(L);

        const yyjson_val *relative = yyjson_obj_get(last_world_joined, "relative");
        if (yyjson_is_bool(relative)) {
            lua_pushstring(L, "relative");
            lua_pushboolean(L, yyjson_get_bool(relative));
            lua_rawset(L, idx_world);
        }

        const yyjson_val *path = yyjson_obj_get(last_world_joined, "path");
        if (yyjson_is_str(path)) {
            lua_pushstring(L, "path");
            lua_pushlstring(L, yyjson_get_str(path), yyjson_get_len(path));
            lua_rawset(L, idx_world);
        }

        lua_rawset(L, IDX_FUNC);
    }

    const yyjson_val *open_to_lan = yyjson_obj_get(root, "open_to_lan");
    if (yyjson_is_bool(open_to_lan)) {
        lua_pushstring(L, "open_to_lan");
        lua_pushboolean(L, yyjson_get_bool(open_to_lan));
        lua_rawset(L, IDX_FUNC);
    }

    const yyjson_val *world = yyjson_obj_get(root, "world");
    if (yyjson_is_obj(world)) {
        lua_pushstring(L, "world");
        lua_newtable(L);
        const int idx_world = lua_gettop(L);

        const yyjson_val *relative = yyjson_obj_get(world, "relative");
        if (yyjson_is_bool(relative)) {
            lua_pushstring(L, "relative");
            lua_pushboolean(L, yyjson_get_bool(relative));
            lua_rawset(L, idx_world);
        }

        const yyjson_val *path = yyjson_obj_get(world, "path");
        if (yyjson_is_str(path)) {
            lua_pushstring(L, "path");
            lua_pushlstring(L, yyjson_get_str(path), yyjson_get_len(path));
            lua_rawset(L, idx_world);
        }

        lua_rawset(L, IDX_FUNC);
    }

    // Epilogue.
    ww_assert(lua_gettop(L) == IDX_FUNC);

    return 1;
}

static int
l_world_log(lua_State *L) {
    static constexpr int IDX_FUNC = 1;

    // Prologue
    struct config_vm *vm = config_vm_from(L);
    struct wrap *wrap = config_vm_get_wrap(vm);
    if (!wrap) {
        return luaL_error(L, STARTUP_ERRMSG("hermes"));
    }

    lua_settop(L, 0);

    // Body
    if (!wrap->instance || wrap->instance->hermes.fd == -1) {
        return luaL_error(L, "no hermes");
    }

    yyjson_doc *state = wrap->instance->hermes.world_log;

    const yyjson_val *root = state ? yyjson_doc_get_root(state) : nullptr;
    if (!yyjson_is_obj(root)) {
        return luaL_error(L, "invalid hermes world log");
    }

    lua_newtable(L);

    const yyjson_val *world = yyjson_obj_get(root, "world");
    if (yyjson_is_obj(world)) {
        lua_pushstring(L, "world");
        lua_newtable(L);
        const int idx_world = lua_gettop(L);

        const yyjson_val *relative = yyjson_obj_get(world, "relative");
        if (yyjson_is_bool(relative)) {
            lua_pushstring(L, "relative");
            lua_pushboolean(L, yyjson_get_bool(relative));
            lua_rawset(L, idx_world);
        }

        const yyjson_val *path = yyjson_obj_get(world, "path");
        if (yyjson_is_str(path)) {
            lua_pushstring(L, "path");
            lua_pushlstring(L, yyjson_get_str(path), yyjson_get_len(path));
            lua_rawset(L, idx_world);
        }

        lua_rawset(L, IDX_FUNC);
    }

    const yyjson_val *type = yyjson_obj_get(root, "type");
    if (yyjson_is_str(type)) {
        lua_pushstring(L, "type");
        lua_pushlstring(L, yyjson_get_str(type), yyjson_get_len(type));
        lua_rawset(L, IDX_FUNC);
    }

    const yyjson_val *time = yyjson_obj_get(root, "time");
    if (yyjson_is_uint(time)) {
        lua_pushstring(L, "time");
        lua_pushinteger(L, yyjson_get_uint(time));
        lua_rawset(L, IDX_FUNC);
    }

    const yyjson_val *atum_running = yyjson_obj_get(root, "atum_running");
    if (yyjson_is_bool(atum_running)) {
        lua_pushstring(L, "atum_running");
        lua_pushboolean(L, yyjson_get_bool(atum_running));
        lua_rawset(L, IDX_FUNC);
    }

    // Epilogue.
    ww_assert(lua_gettop(L) == IDX_FUNC);

    return 1;
}

static int
l_text_legacy(lua_State *L, struct wrap *wrap) {
    static constexpr int ARG_TEXT = 1;
    static constexpr int ARG_X = 2;
    static constexpr int ARG_Y = 3;
    static constexpr int ARG_COLOR = 4;
    static constexpr int ARG_SIZE = 5;
    static constexpr int ARG_SHADER = 6;

    ww_log(LOG_WARN, "using legacy text creation code path - update your configuration");

    const char *data = luaL_checkstring(L, ARG_TEXT);
    int x = luaL_checkinteger(L, ARG_X);
    int y = luaL_checkinteger(L, ARG_Y);

    float rgba[4] = {1.0, 1.0, 1.0, 1.0};
    if (lua_gettop(L) >= ARG_COLOR) {
        const char *raw_color = luaL_checkstring(L, ARG_COLOR);

        uint8_t u8_rgba[4] = {};
        if (config_parse_hex(u8_rgba, raw_color) != 0) {
            return luaL_error(L, "expected a valid hex color, got '%s'", raw_color);
        }

        rgba[0] = (float)u8_rgba[0] / UINT8_MAX;
        rgba[1] = (float)u8_rgba[1] / UINT8_MAX;
        rgba[2] = (float)u8_rgba[2] / UINT8_MAX;
        rgba[3] = (float)u8_rgba[3] / UINT8_MAX;
    }

    int size = 1;
    if (lua_gettop(L) >= ARG_SIZE) {
        size = luaL_checkinteger(L, ARG_SIZE);
    }

    char *shader_name = nullptr;
    if (lua_gettop(L) >= ARG_SHADER) {
        shader_name = ww_strdup(luaL_checkstring(L, ARG_SHADER));
    }
    lua_settop(L, ARG_SHADER);

    struct scene_text_options options = {
        .x = x,
        .y = y,
        .rgba = {rgba[0], rgba[1], rgba[2], rgba[3]},
        .size_multiplier = size,
        .depth = DEFAULT_DEPTH,
        .shader_name = shader_name,
    };

    // Body
    struct scene_text **text = lua_newuserdata(L, sizeof(*text));
    check_alloc(text);

    luaL_getmetatable(L, METATABLE_TEXT);
    lua_setmetatable(L, -2);

    *text = scene_add_text(wrap->scene, data, &options);
    free(options.shader_name);
    if (!*text) {
        return luaL_error(L, "failed to create text");
    }

    // Epilogue. The userdata (text) was already pushed to the stack by the above code.
    return 1;
}

static int
l_text(lua_State *L) {
    static constexpr int ARG_TEXT = 1;
    static constexpr int ARG_OPTIONS = 2;

    // Prologue
    struct config_vm *vm = config_vm_from(L);
    struct wrap *wrap = config_vm_get_wrap(vm);
    if (!wrap) {
        return luaL_error(L, STARTUP_ERRMSG("text"));
    }

    const char *data = luaL_checkstring(L, ARG_TEXT);

    if (!lua_istable(L, ARG_OPTIONS)) {
        return l_text_legacy(L, wrap);
    }
    lua_settop(L, ARG_OPTIONS);

    struct scene_text_options options = {};

    lua_pushstring(L, "x");
    lua_rawget(L, ARG_OPTIONS);
    if (lua_type(L, -1) != LUA_TNUMBER) {
        return luaL_error(L, "expected 'x' to be of type 'number', was '%s'", luaL_typename(L, -1));
    }
    options.x = lua_tointeger(L, -1);
    lua_pop(L, 1);

    lua_pushstring(L, "y");
    lua_rawget(L, ARG_OPTIONS);
    if (lua_type(L, -1) != LUA_TNUMBER) {
        return luaL_error(L, "expected 'y' to be of type 'number', was '%s'", luaL_typename(L, -1));
    }
    options.y = lua_tointeger(L, -1);
    lua_pop(L, 1);

    lua_pushstring(L, "color");
    lua_rawget(L, ARG_OPTIONS);
    if (lua_type(L, -1) == LUA_TSTRING) {
        const char *raw_color = lua_tostring(L, -1);

        uint8_t u8_rgba[4] = {};
        if (config_parse_hex(u8_rgba, raw_color) != 0) {
            return luaL_error(L, "expected a valid hex color, got '%s'", raw_color);
        }

        options.rgba[0] = (float)u8_rgba[0] / UINT8_MAX;
        options.rgba[1] = (float)u8_rgba[1] / UINT8_MAX;
        options.rgba[2] = (float)u8_rgba[2] / UINT8_MAX;
        options.rgba[3] = (float)u8_rgba[3] / UINT8_MAX;
    } else {
        options.rgba[0] = options.rgba[1] = options.rgba[2] = options.rgba[3] = 1;
    }
    lua_pop(L, 1);

    lua_pushstring(L, "size");
    lua_rawget(L, ARG_OPTIONS);
    if (lua_type(L, -1) == LUA_TNUMBER) {
        options.size_multiplier = lua_tointeger(L, -1);
    } else {
        options.size_multiplier = 1;
    }
    lua_pop(L, 1);

    lua_pushstring(L, "shader");
    lua_rawget(L, ARG_OPTIONS);
    if (lua_type(L, -1) == LUA_TSTRING) {
        options.shader_name = ww_strdup(lua_tostring(L, -1));
    }
    lua_pop(L, 1);

    lua_pushstring(L, "depth");
    lua_rawget(L, ARG_OPTIONS);
    if (lua_type(L, -1) == LUA_TNUMBER) {
        options.depth = lua_tointeger(L, -1);
    } else {
        options.depth = DEFAULT_DEPTH;
    }
    lua_pop(L, 1);

    // Body
    struct scene_text **text = lua_newuserdata(L, sizeof(*text));
    check_alloc(text);

    luaL_getmetatable(L, METATABLE_TEXT);
    lua_setmetatable(L, -2);

    *text = scene_add_text(wrap->scene, data, &options);
    free(options.shader_name);
    if (!*text) {
        return luaL_error(L, "failed to create text");
    }

    // Epilogue. The userdata (text) was already pushed to the stack by the above code.
    return 1;
}

static int
l_log(lua_State *L) {
    ww_log(LOG_INFO, "lua: %s", lua_tostring(L, 1));
    return 0;
}

static int
l_log_error(lua_State *L) {
    ww_log(LOG_ERROR, "lua: %s", lua_tostring(L, 1));
    return 0;
}

static int
l_register(lua_State *L) {
    static constexpr int ARG_SIGNAL = 1;
    static constexpr int ARG_HANDLER = 2;

    // Prologue
    struct config_vm *vm = config_vm_from(L);

    const char *signal = luaL_checkstring(L, ARG_SIGNAL);
    luaL_argcheck(L, lua_type(L, ARG_HANDLER) == LUA_TFUNCTION, ARG_HANDLER,
                  "handler must be a function");

    lua_settop(L, ARG_HANDLER);

    // Body
    config_vm_register_event(vm, L, signal);

    // Epilogue
    return 0;
}

static int
l_setenv(lua_State *L) {
    static constexpr int ARG_NAME = 1;
    static constexpr int ARG_VALUE = 2;

    // Prologue
    const char *name = luaL_checkstring(L, ARG_NAME);
    const char *value = nullptr;
    switch (lua_type(L, ARG_VALUE)) {
    case LUA_TSTRING:
        value = lua_tostring(L, ARG_VALUE);
        break;
    case LUA_TNIL:
        break;
    default:
        return luaL_error(L, "expected value to be of type 'string' or 'nil', was '%s'",
                          luaL_typename(L, ARG_VALUE));
    }

    lua_settop(L, ARG_VALUE);

    // Body
    if (value) {
        setenv(name, value, 1);
        env_passthrough_set(name, value);
    } else {
        unsetenv(name);
        env_passthrough_unset(name);
    }

    // Epilogue
    return 0;
}

static int
l_toggle_fullscreen(lua_State *L) {
    struct config_vm *vm = config_vm_from(L);
    struct wrap *wrap = config_vm_get_wrap(vm);
    if (!wrap) {
        return luaL_error(L, STARTUP_ERRMSG("toggle_fullscreen"));
    }

    wrap_lua_toggle_fullscreen(wrap);
    return 0;
}

static const struct luaL_Reg lua_lib[] = {
    // public (see api.lua)
    {"active_res", l_active_res},
    {"current_time", l_current_time},
    {"exec", l_exec},
    {"floating_shown", l_floating_shown},
    {"image", l_image},
    {"mirror", l_mirror},
    {"press_key", l_press_key},
    {"get_key", l_get_key},
    {"profile", l_profile},
    {"set_keymap", l_set_keymap},
    {"set_remaps", l_set_remaps},
    {"set_resolution", l_set_resolution},
    {"set_sensitivity", l_set_sensitivity},
    {"set_raw_sensitivity", l_set_raw_sensitivity},
    {"show_floating", l_show_floating},
    {"sleep", l_sleep},
    {"state", l_state},
    {"hermes", l_hermes},
    {"world_log", l_world_log},
    {"text", l_text},
    {"toggle_fullscreen", l_toggle_fullscreen},

    // private (see init.lua)
    {"log", l_log},
    {"log_error", l_log_error},
    {"register", l_register},
    {"setenv", l_setenv},
    {"spawn", l_spawn},
    {nullptr, nullptr},
};

int
config_api_init(struct config_vm *vm) {
    config_vm_register_lib(vm, lua_lib, "priv_waywall");

    // Create the metatable for "image" objects.
    luaL_newmetatable(vm->L, METATABLE_IMAGE); // stack: n+1
    lua_pushstring(vm->L, "__gc");             // stack: n+2
    lua_pushcfunction(vm->L, image_gc);        // stack: n+3
    lua_settable(vm->L, -3);                   // stack: n+1
    lua_pushstring(vm->L, "__index");          // stack: n+2
    lua_pushcfunction(vm->L, image_index);     // stack: n+3
    lua_settable(vm->L, -3);                   // stack: n+1
    lua_pop(vm->L, 1);                         // stack: n

    // Create the metatable for "mirror" objects.
    luaL_newmetatable(vm->L, METATABLE_MIRROR); // stack: n+1
    lua_pushstring(vm->L, "__gc");              // stack: n+2
    lua_pushcfunction(vm->L, mirror_gc);        // stack: n+3
    lua_settable(vm->L, -3);                    // stack: n+1
    lua_pushstring(vm->L, "__index");           // stack: n+2
    lua_pushcfunction(vm->L, mirror_index);     // stack: n+3
    lua_settable(vm->L, -3);                    // stack: n+1
    lua_pop(vm->L, 1);                          // stack: n

    // Create the metatable for "text" objects.
    luaL_newmetatable(vm->L, METATABLE_TEXT); // stack: n+1
    lua_pushstring(vm->L, "__gc");            // stack: n+2
    lua_pushcfunction(vm->L, text_gc);        // stack: n+3
    lua_settable(vm->L, -3);                  // stack: n+1
    lua_pushstring(vm->L, "__index");         // stack: n+2
    lua_pushcfunction(vm->L, text_index);     // stack: n+3
    lua_settable(vm->L, -3);                  // stack: n+1
    lua_pop(vm->L, 1);                        // stack: n

    for (size_t i = 0; i < STATIC_ARRLEN(EMBEDDED_LUA); i++) {
        if (config_vm_exec_bcode(vm, EMBEDDED_LUA[i].data, EMBEDDED_LUA[i].size,
                                 EMBEDDED_LUA[i].name) != 0) {
            return 1;
        }
    }

    return 0;
}
