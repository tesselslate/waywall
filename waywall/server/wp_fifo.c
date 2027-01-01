#include "server/wp_fifo.h"
#include "fifo-v1-client-protocol.h"
#include "fifo-v1-server-protocol.h"
#include "server/backend.h"
#include "server/server.h"
#include "server/surface.h"
#include "util/alloc.h"
#include "util/prelude.h"
#include <stdlib.h>

static constexpr int SRV_FIFO_MANAGER_VERSION = 1;

static void
fifo_surface_destroy(struct wl_listener *listener, void *data) {
    struct server_fifo *fifo = wl_container_of(listener, fifo, on_surface_destroy);
    wl_list_remove(&fifo->on_surface_destroy.link);
    fifo->surface = nullptr;
}

static void
fifo_resource_destroy(struct wl_resource *resource) {
    struct server_fifo *fifo = wl_resource_get_user_data(resource);

    if (fifo->surface) {
        wl_list_remove(&fifo->on_surface_destroy.link);
        fifo->surface->fifo = nullptr;
    }

    wp_fifo_v1_destroy(fifo->remote);
    free(fifo);
}

static void
fifo_set_barrier(struct wl_client *client, struct wl_resource *resource) {
    struct server_fifo *fifo = wl_resource_get_user_data(resource);

    if (!fifo->surface) {
        wl_resource_post_error(resource, WP_FIFO_V1_ERROR_SURFACE_DESTROYED,
                               "the associated surface with wp_fifo_v1 no longer exists");
        return;
    }

    wp_fifo_v1_set_barrier(fifo->remote);
}

static void
fifo_wait_barrier(struct wl_client *client, struct wl_resource *resource) {
    struct server_fifo *fifo = wl_resource_get_user_data(resource);

    if (!fifo->surface) {
        wl_resource_post_error(resource, WP_FIFO_V1_ERROR_SURFACE_DESTROYED,
                               "the associated surface with wp_fifo_v1 no longer exists");
        return;
    }

    wp_fifo_v1_wait_barrier(fifo->remote);
}

static void
fifo_destroy(struct wl_client *client, struct wl_resource *resource) {
    wl_resource_destroy(resource);
}

static const struct wp_fifo_v1_interface fifo_impl = {
    .set_barrier = fifo_set_barrier,
    .wait_barrier = fifo_wait_barrier,
    .destroy = fifo_destroy,
};

static void
fifo_manager_destroy(struct wl_client *client, struct wl_resource *resource) {
    wl_resource_destroy(resource);
}

static void
fifo_manager_get_fifo(struct wl_client *client, struct wl_resource *resource, uint32_t id,
                      struct wl_resource *surface_resource) {
    struct server_fifo_manager *fifo_manager = wl_resource_get_user_data(resource);
    struct server_surface *surface = server_surface_from_resource(surface_resource);

    if (surface->fifo) {
        wl_resource_post_error(resource, WP_FIFO_MANAGER_V1_ERROR_ALREADY_EXISTS,
                               "wp_fifo_manager_v1 already exists for given surface");
        return;
    }

    struct server_fifo *fifo = zalloc(1, sizeof(*fifo));
    check_alloc(fifo);

    fifo->resource =
        wl_resource_create(client, &wp_fifo_v1_interface, wl_resource_get_version(resource), id);
    check_alloc(fifo->resource);
    wl_resource_set_implementation(fifo->resource, &fifo_impl, fifo, fifo_resource_destroy);

    fifo->surface = surface;
    surface->fifo = fifo;

    fifo->remote = wp_fifo_manager_v1_get_fifo(fifo_manager->remote, surface->remote);
    check_alloc(fifo->remote);

    fifo->on_surface_destroy.notify = fifo_surface_destroy;
    wl_signal_add(&surface->events.destroy, &fifo->on_surface_destroy);
}

static const struct wp_fifo_manager_v1_interface fifo_manager_impl = {
    .destroy = fifo_manager_destroy,
    .get_fifo = fifo_manager_get_fifo,
};

static void
on_global_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    ww_assert(version <= SRV_FIFO_MANAGER_VERSION);

    struct wl_resource *resource =
        wl_resource_create(client, &wp_fifo_manager_v1_interface, version, id);
    check_alloc(resource);
    wl_resource_set_implementation(resource, &fifo_manager_impl, data, nullptr);
}

static void
on_display_destroy(struct wl_listener *listener, void *data) {
    struct server_fifo_manager *fifo_manager =
        wl_container_of(listener, fifo_manager, on_display_destroy);

    wl_global_destroy(fifo_manager->global);

    wl_list_remove(&fifo_manager->on_display_destroy.link);

    free(fifo_manager);
}

struct server_fifo_manager *
server_fifo_manager_create(struct server *server) {
    struct server_fifo_manager *fifo_manager = zalloc(1, sizeof(*fifo_manager));
    check_alloc(fifo_manager);

    fifo_manager->global = wl_global_create(server->display, &wp_fifo_manager_v1_interface,
                                            SRV_FIFO_MANAGER_VERSION, fifo_manager, on_global_bind);
    check_alloc(fifo_manager->global);

    fifo_manager->remote = server->backend->fifo_manager;

    fifo_manager->on_display_destroy.notify = on_display_destroy;
    wl_display_add_destroy_listener(server->display, &fifo_manager->on_display_destroy);

    return fifo_manager;
}
