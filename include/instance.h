#pragma once

#include "inotify.h"
#include "util/str.h"
#include <stdint.h>
#include <sys/types.h>
#include <yyjson.h>

struct instance {
    char *dir;
    pid_t pid;

    // NOTE: set to -1 if state output is missing
    int state_wd, state_fd;
    struct instance_state {
        enum {
            SCREEN_TITLE,
            SCREEN_WAITING,
            SCREEN_GENERATING,
            SCREEN_PREVIEWING,
            SCREEN_INWORLD,
            SCREEN_WALL,
        } screen;
        union {
            int percent;
            enum {
                INWORLD_UNPAUSED,
                INWORLD_PAUSED,
                INWORLD_MENU,
            } inworld;
        } data;
    } state;

    struct {
        // NOTE: set to -1 if hermes is missing
        int wd, fd;
        int world_log_wd, world_log_fd;

        yyjson_doc *state, *world_log;
    } hermes;

    struct server_view *view;
};

struct instance *instance_create(struct server_view *view, struct inotify *inotify);
void instance_destroy(struct instance *instance);
strbuf instance_get_state_path(struct instance *instance);
void instance_state_update(struct instance *instance);
strbuf instance_get_hermes_path(struct instance *instance);
bool instance_hermes_update(struct instance *instance);
void instance_state_update_from_hermes(struct instance *instance);
strbuf instance_get_world_log_path(struct instance *instance);
void instance_world_log_update(struct instance *instance);
