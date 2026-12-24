#define _GNU_SOURCE
#include <X11/Xlib.h>
#include <X11/extensions/Xrandr.h>

#include "preflight.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VIRTUAL_OUTPUT "Virtual-1-1"
#define PHYSICAL_OUTPUT "eDP-1"

typedef struct {
    RRProvider id;
    XRRProviderInfo *info;
} ProviderMatch;

static int x_error_code;

static int preflight_x_error(Display *display, XErrorEvent *event) {
    char message[256];
    XGetErrorText(display, event->error_code, message, sizeof(message));
    fprintf(stderr, "preflight: X11 error: %s (error=%u request=%u)\n",
            message, event->error_code, event->request_code);
    x_error_code = event->error_code;
    return 0;
}

static int vkms_is_loaded(void) {
    FILE *file = fopen("/proc/modules", "r");
    char line[512];
    char name[256];
    if (!file) {
        perror("preflight: cannot read /proc/modules");
        return -1;
    }
    while (fgets(line, sizeof(line), file)) {
        if (sscanf(line, "%255s", name) == 1 && strcmp(name, "vkms") == 0) {
            fclose(file);
            return 1;
        }
    }
    fclose(file);
    return 0;
}

static int find_output(Display *display, XRRScreenResources *resources,
                       const char *name, RROutput *output, Connection *connection) {
    int i;
    for (i = 0; i < resources->noutput; i++) {
        XRROutputInfo *info = XRRGetOutputInfo(display, resources, resources->outputs[i]);
        int match = 0;
        if (!info) continue;
        if (info->name && strcmp(info->name, name) == 0) {
            *output = resources->outputs[i];
            *connection = info->connection;
            match = 1;
        }
        XRRFreeOutputInfo(info);
        if (match) return 1;
    }
    return 0;
}

static int find_provider_for_output(Display *display, XRRScreenResources *resources,
                                    RROutput output, unsigned int capability,
                                    ProviderMatch *match) {
    XRRProviderResources *providers = XRRGetProviderResources(display, DefaultRootWindow(display));
    int i;
    if (!providers) return 0;
    for (i = 0; i < providers->nproviders; i++) {
        RRProvider id = providers->providers[i];
        XRRProviderInfo *info = XRRGetProviderInfo(display, resources, id);
        int j;
        int found = 0;
        if (!info) continue;
        if (info->capabilities & capability) {
            for (j = 0; j < info->noutputs; j++) {
                if (info->outputs[j] == output) {
                    match->id = id;
                    match->info = info;
                    found = 1;
                    break;
                }
            }
        }
        if (!found) XRRFreeProviderInfo(info);
        if (found) break;
    }
    XRRFreeProviderResources(providers);
    return match->info != NULL;
}

static int has_source_association(const ProviderMatch *sink, RRProvider source) {
    int i;
    if (!sink->info) return 0;
    for (i = 0; i < sink->info->nassociatedproviders; i++) {
        if (sink->info->associated_providers[i] == source &&
            (sink->info->associated_capability[i] & RR_Capability_SourceOutput))
            return 1;
    }
    return 0;
}

int preflight_check(void) {
    Display *display = NULL;
    XErrorHandler previous_handler = NULL;
    XRRScreenResources *resources = NULL;
    ProviderMatch sink = {0, NULL};
    ProviderMatch source = {0, NULL};
    RROutput virtual_output = 0;
    RROutput physical_output = 0;
    Connection virtual_connection = RR_UnknownConnection;
    Connection physical_connection = RR_UnknownConnection;
    int event_base = 0;
    int error_base = 0;
    int loaded = vkms_is_loaded();
    int result = 1;

    if (loaded < 0) return 1;
    if (!loaded) {
        fprintf(stderr,
                "preflight: ERROR: VKMS is not loaded (/proc/modules has no vkms entry).\n"
                "preflight: Stop; VKMS must be loaded before XLibre starts. "
                "This check never invokes modprobe.\n");
        return 1;
    }
    printf("preflight: VKMS is loaded\n");

    display = XOpenDisplay(NULL);
    if (!display) {
        fprintf(stderr, "preflight: ERROR: cannot open X display; check DISPLAY and XAUTHORITY.\n");
        goto out;
    }
    previous_handler = XSetErrorHandler(preflight_x_error);
    if (!XRRQueryExtension(display, &event_base, &error_base)) {
        fprintf(stderr, "preflight: ERROR: RandR is unavailable on this X server.\n");
        goto out;
    }
    resources = XRRGetScreenResourcesCurrent(display, DefaultRootWindow(display));
    if (!resources) {
        fprintf(stderr, "preflight: ERROR: cannot query RandR screen resources.\n");
        goto out;
    }

    if (!find_output(display, resources, VIRTUAL_OUTPUT,
                     &virtual_output, &virtual_connection)) {
        fprintf(stderr, "preflight: ERROR: virtual output %s is missing.\n", VIRTUAL_OUTPUT);
        goto out;
    }
    if (virtual_connection != RR_Connected) {
        fprintf(stderr, "preflight: ERROR: virtual output %s is not connected (connection=%d).\n",
                VIRTUAL_OUTPUT, (int)virtual_connection);
        goto out;
    }
    printf("preflight: virtual output %s is available\n", VIRTUAL_OUTPUT);

    if (!find_output(display, resources, PHYSICAL_OUTPUT,
                     &physical_output, &physical_connection)) {
        fprintf(stderr, "preflight: ERROR: physical output %s is missing.\n", PHYSICAL_OUTPUT);
        goto out;
    }
    if (physical_connection != RR_Connected) {
        fprintf(stderr, "preflight: ERROR: physical output %s is not connected (connection=%d).\n",
                PHYSICAL_OUTPUT, (int)physical_connection);
        goto out;
    }

    if (!find_provider_for_output(display, resources, virtual_output,
                                  RR_Capability_SinkOutput, &sink)) {
        fprintf(stderr,
                "preflight: ERROR: no RandR sink provider owns %s; "
                "the VKMS provider is missing or has the wrong capabilities.\n",
                VIRTUAL_OUTPUT);
        goto out;
    }
    if (!find_provider_for_output(display, resources, physical_output,
                                  RR_Capability_SourceOutput, &source)) {
        fprintf(stderr,
                "preflight: ERROR: no RandR source provider owns %s; "
                "the Intel source provider is missing or has the wrong capabilities.\n",
                PHYSICAL_OUTPUT);
        goto out;
    }
    if (!has_source_association(&sink, source.id)) {
        fprintf(stderr,
                "preflight: ERROR: required provider association is missing: "
                "VKMS sink 0x%lx -> Intel source 0x%lx.\n",
                (unsigned long)sink.id, (unsigned long)source.id);
        goto out;
    }

    printf("preflight: VKMS sink provider 0x%lx (%s)\n",
           (unsigned long)sink.id, sink.info->name);
    printf("preflight: Intel source provider 0x%lx (%s)\n",
           (unsigned long)source.id, source.info->name);
    printf("preflight: provider association verified\n");
    printf("preflight: OK; display and provider state are ready for activation/streaming checks\n");
    result = 0;

out:
    if (display) {
        XSync(display, False);
        if (x_error_code) {
            fprintf(stderr, "preflight: ERROR: X11 query failed; refusing to continue.\n");
            result = 1;
        }
    }
    if (sink.info) XRRFreeProviderInfo(sink.info);
    if (source.info) XRRFreeProviderInfo(source.info);
    if (resources) XRRFreeScreenResources(resources);
    if (display) {
        XSetErrorHandler(previous_handler);
        XCloseDisplay(display);
    }
    return result;
}

#ifdef PREFLIGHT_STANDALONE
int main(void) {
    return preflight_check();
}
#endif
