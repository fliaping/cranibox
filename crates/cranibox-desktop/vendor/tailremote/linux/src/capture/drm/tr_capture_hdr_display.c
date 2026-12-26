#include "tr_capture_hdr_display.h"

#include <drm.h>
#include <drm_mode.h>
#include <fcntl.h>
#include <glob.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

bool tr_capture_hdr_metadata(const void *data, size_t size) {
    struct hdr_output_metadata metadata;
    if (!data || size != sizeof(metadata)) return false;
    memcpy(&metadata, data, sizeof(metadata));
    return metadata.metadata_type == 0 && metadata.hdmi_metadata_type1.metadata_type == 0 &&
           metadata.hdmi_metadata_type1.eotf == 2;
}

static uint64_t property_value(int fd, uint32_t id, uint32_t type, const char *name) {
    uint32_t ids[128];
    uint64_t values[128];
    struct drm_mode_obj_get_properties props = {.obj_id = id, .obj_type = type,
        .count_props = 128, .props_ptr = (uintptr_t)ids, .prop_values_ptr = (uintptr_t)values};
    if (ioctl(fd, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &props) < 0 || props.count_props > 128)
        return 0;
    for (uint32_t i = 0; i < props.count_props; i++) {
        struct drm_mode_get_property prop = {.prop_id = ids[i]};
        if (ioctl(fd, DRM_IOCTL_MODE_GETPROPERTY, &prop) == 0 && !strcmp(prop.name, name))
            return values[i];
    }
    return 0;
}

static bool connector_hdr(int fd, uint32_t id) {
    struct drm_set_client_cap cap = {.capability = DRM_CLIENT_CAP_ATOMIC, .value = 1};
    if (ioctl(fd, DRM_IOCTL_SET_CLIENT_CAP, &cap) < 0) return false;
    uint32_t crtc = (uint32_t)property_value(fd, id, DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID");
    if (!crtc || !property_value(fd, crtc, DRM_MODE_OBJECT_CRTC, "ACTIVE")) return false;
    uint32_t blob_id = (uint32_t)property_value(fd, id, DRM_MODE_OBJECT_CONNECTOR, "HDR_OUTPUT_METADATA");
    if (!blob_id) return false;
    struct hdr_output_metadata metadata = {0};
    struct drm_mode_get_blob blob = {.blob_id = blob_id, .length = sizeof(metadata),
        .data = (uintptr_t)&metadata};
    return ioctl(fd, DRM_IOCTL_MODE_GETPROPBLOB, &blob) == 0 &&
           tr_capture_hdr_metadata(&metadata, blob.length);
}

bool tr_capture_display_hdr(const tr_display_t *display) {
    if (!display || display->headless || !display->id[0]) return false;
    glob_t paths = {0};
    if (glob("/sys/class/drm/card*-*/connector_id", 0, NULL, &paths) != 0) {
        globfree(&paths);
        return false;
    }
    bool hdr = false;
    unsigned matches = 0;
    for (size_t i = 0; i < paths.gl_pathc; i++) {
        const char *entry = paths.gl_pathv[i] + strlen("/sys/class/drm/");
        const char *dash = strchr(entry, '-');
        const char *slash = strchr(entry, '/');
        if (!dash || !slash || slash <= dash ||
            (size_t)(slash - dash - 1) != strlen(display->id) ||
            strncmp(dash + 1, display->id, (size_t)(slash - dash - 1))) continue;
        matches++;
        unsigned id = 0;
        FILE *file = fopen(paths.gl_pathv[i], "r");
        if (!file) continue;
        int scanned = fscanf(file, "%u", &id);
        fclose(file);
        if (scanned != 1) continue;
        char device[64];
        snprintf(device, sizeof(device), "/dev/dri/%.*s", (int)(dash - entry), entry);
        int fd = open(device, O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        hdr = connector_hdr(fd, id);
        close(fd);
    }
    globfree(&paths);
    return matches == 1 && hdr;
}
