#include "tr_capture.h"
#include "capture/tr_portal_session.h"
#include "tr_json.h"
#include <math.h>
#include <string.h>

void tr_host_write_display_json(tr_jb_t *jb, const tr_display_t *d, bool hdr, tr_capture_backend_t backend) {
    tr_jb_obj_begin(jb);
    tr_jb_kv_str(jb, "id", d->id);
    tr_jb_kv_str(jb, "name", d->name[0] ? d->name : d->id);
    float scale = (d->scale > 0.1f) ? d->scale : 1.0f;
    int32_t logical_w = (int32_t)lroundf((float)d->width / scale);
    int32_t logical_h = (int32_t)lroundf((float)d->height / scale);
    tr_jb_kv_int(jb, "width", logical_w > 0 ? logical_w : d->width);
    tr_jb_kv_int(jb, "height", logical_h > 0 ? logical_h : d->height);
    tr_jb_kv_int(jb, "pixelWidth", d->width);
    tr_jb_kv_int(jb, "pixelHeight", d->height);
    tr_jb_kv_int(jb, "refreshRate", d->refresh_hz > 0 ? d->refresh_hz : 60);
    tr_jb_kv_bool(jb, "primary", d->primary);
    tr_jb_kv_bool(jb, "isVirtual", d->headless);
    tr_jb_kv_bool(jb, "hdr", hdr && backend == TR_CAPTURE_BACKEND_PORTAL);
    if (tr_capture_kwin_virtual() && !strcmp(d->id, "Virtual-0"))
        tr_jb_kv_bool(jb, "resizeOnOffer", true);
    if (!d->headless) {
        tr_jb_kv_arr_begin(jb, "modes");
        tr_jb_arr_end(jb);
    }
    tr_jb_obj_end(jb);
}
