#pragma once

#include "server/server.h"
#include <wayland-server-core.h>
#include <wayland-util.h>

struct server_fifo_manager {
    struct wl_global *global;
    struct server *server;
    struct wp_fifo_manager_v1 *remote;

    struct wl_listener on_display_destroy;
};

struct server_fifo {
    struct wl_resource *resource;
    struct server_surface *surface;
    struct wp_fifo_v1 *remote;

    struct wl_listener on_surface_destroy;

    bool pending_set_barrier;
    bool pending_wait_barrier;
};

struct server_fifo_manager *server_fifo_manager_create(struct server *server);
