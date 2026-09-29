/*
 * The sensor's controls, declared rather than drawn.
 *
 * These 24 lived in a JavaScript table inside this file's neighbour, built into
 * a sidebar by a hand-written renderer and written back through
 * /control?var=X&val=N. That was a second implementation of what
 * bitbang_settings does -- typed controls, ranges, choices, dependencies,
 * seeding from the device -- in a C string, changeable only by reflashing, and
 * it is gone. The page keeps the video and the audio element; the controls are
 * a table the settings page renders and a terminal client could read.
 *
 * What moved into the device with them, which is the point:
 *
 *   - the register numbers. framesize_t shifts when Espressif inserts a size
 *     (2.1.7 added 128X128 and 320X320 near the front, moving VGA from 8 to
 *     10), and a page carrying the old numbering labels a VGA stream XGA. The
 *     wire now carries "VGA" and the mapping stays beside the sensor.
 *   - quality's inversion. jpeg_quality is 4..63 with lower meaning better, so
 *     the old page reversed the slider in the browser. Declared here as 1..60
 *     with higher meaning better, mapped in the setter.
 *   - the dependencies. A manual control is meaningless while its automatic
 *     counterpart is on, and two of the four are the other way round -- see
 *     the refine hooks.
 *
 * Register, PLL and windowing controls stay out, as they were out of the page:
 * they are sensor-bringup tools and a bad register write wedges the sensor.
 *
 * Twenty of the twenty-four carry a `hint`. The bar is that the label alone
 * does not answer the question: brightness, contrast, saturation and the effect
 * list do, so they carry none, and adding one to those would be noise in a
 * column where the dotted underline is supposed to mean something.
 *
 * Several earn theirs by explaining a relationship rather than a word. Mirror
 * and Flip are only distinguishable by which axis. Exposure level does nothing
 * while automatic exposure is on, which is a question this example has already
 * caused once. And White balance gain being what the Mode presets act on is the
 * least guessable thing on the tab.
 *
 * Every hint is bytes on every declaration and a sentence that can go quietly
 * wrong: nothing enforces it and no test will catch it drifting from what the
 * setting does.
 */
#include <string.h>
#include "esp_camera.h"
#include "esp_log.h"
#include "bitbang_settings.h"
#include "camera_settings.h"

static const char *TAG = "camera_settings";

#define GROUP "Camera"

/* Every getter reads s->status, which the driver keeps in step with the
 * registers, and every setter calls the driver and reports what it said. The
 * range was already checked against the declaration before we are called, so
 * anything left is the sensor's own refusal.
 *
 * A macro because the alternative is 24 pairs of five identical lines, where
 * the interesting part of each is three tokens. Spelling them out would bury
 * the four that are not like the others. */
#define CAM_INT(name, field, setter)                                           \
    static long name##_get(void)                                               \
    {                                                                          \
        sensor_t *s = esp_camera_sensor_get();                                 \
        return s ? (long) s->status.field : 0;                                 \
    }                                                                          \
    static esp_err_t name##_set(long v, char *err, size_t errlen)              \
    {                                                                          \
        sensor_t *s = esp_camera_sensor_get();                                 \
        if (s == NULL) {                                                       \
            snprintf(err, errlen, "no camera");                                \
            return ESP_FAIL;                                                   \
        }                                                                      \
        if (s->setter(s, (int) v) < 0) {                                       \
            snprintf(err, errlen, "the sensor refused it");                    \
            return ESP_FAIL;                                                   \
        }                                                                      \
        return ESP_OK;                                                         \
    }

#define CAM_BOOL(name, field, setter)                                          \
    static bool name##_get(void)                                               \
    {                                                                          \
        sensor_t *s = esp_camera_sensor_get();                                  \
        return s ? s->status.field != 0 : false;                               \
    }                                                                          \
    static esp_err_t name##_set(bool v, char *err, size_t errlen)              \
    {                                                                          \
        sensor_t *s = esp_camera_sensor_get();                                 \
        if (s == NULL) {                                                       \
            snprintf(err, errlen, "no camera");                                \
            return ESP_FAIL;                                                   \
        }                                                                      \
        if (s->setter(s, v ? 1 : 0) < 0) {                                     \
            snprintf(err, errlen, "the sensor refused it");                    \
            return ESP_FAIL;                                                   \
        }                                                                      \
        return ESP_OK;                                                         \
    }

CAM_INT (brightness, brightness, set_brightness)
CAM_INT (contrast,   contrast,   set_contrast)
CAM_INT (saturation, saturation, set_saturation)
CAM_INT (ae_level,   ae_level,   set_ae_level)
CAM_INT (aec_value,  aec_value,  set_aec_value)
CAM_INT (agc_gain,   agc_gain,   set_agc_gain)

CAM_BOOL(hmirror,  hmirror,  set_hmirror)
CAM_BOOL(vflip,    vflip,    set_vflip)
CAM_BOOL(aec,      aec,      set_exposure_ctrl)
CAM_BOOL(aec2,     aec2,     set_aec2)
CAM_BOOL(agc,      agc,      set_gain_ctrl)
CAM_BOOL(awb,      awb,      set_whitebal)
CAM_BOOL(awb_gain, awb_gain, set_awb_gain)
CAM_BOOL(bpc,      bpc,      set_bpc)
CAM_BOOL(wpc,      wpc,      set_wpc)
CAM_BOOL(raw_gma,  raw_gma,  set_raw_gma)
CAM_BOOL(lenc,     lenc,     set_lenc)
CAM_BOOL(dcw,      dcw,      set_dcw)
CAM_BOOL(colorbar, colorbar, set_colorbar)

/* -- quality, which is the sensor's register upside down -- */

/* jpeg_quality is 4..63 and *lower* is better, so a slider labelled Quality
 * got worse as you dragged it right. The old page flipped it in the browser and
 * left the wire alone, which made the inversion a property of one renderer.
 *
 * Declared 1..60, higher better, and mapped here: 64 - declared. So 1 is the
 * sensor's 63 and 60 is its 4, the two ends of what it accepts. The number on
 * screen is now the one a person means, and a terminal client sending 60 gets
 * the best picture rather than the worst. */
#define QUALITY_FLIP 64

static long quality_get(void)
{
    sensor_t *s = esp_camera_sensor_get();
    return s ? QUALITY_FLIP - (long) s->status.quality : 0;
}

static esp_err_t quality_set(long v, char *err, size_t errlen)
{
    sensor_t *s = esp_camera_sensor_get();
    if (s == NULL) {
        snprintf(err, errlen, "no camera");
        return ESP_FAIL;
    }
    if (s->set_quality(s, (int) (QUALITY_FLIP - v)) < 0) {
        snprintf(err, errlen, "the sensor refused it");
        return ESP_FAIL;
    }
    return ESP_OK;
}

/* -- the enums: names on the wire, numbers next to the sensor -- */

/* These three are contiguous from zero, so the index in the list *is* the
 * register value and one table serves both directions -- no {value, name} pairs
 * and no second list to drift.
 *
 * Checked in the driver rather than assumed, because an inserted value would
 * break it silently, which is exactly what happened to framesize below.
 * sensor.h says `uint8_t special_effect;//0 - 6` and `wb_mode;//0 - 4`, and
 * gainceiling_t opens with GAINCEILING_2X carrying no explicit value. If a
 * driver ever inserts one, these want the framesize treatment. */
static const char *const EFFECTS[] = {
    "None", "Negative", "Grayscale", "Red", "Green", "Blue", "Sepia", NULL,
};
static const char *const CEILINGS[] = {
    "2x", "4x", "8x", "16x", "32x", "64x", "128x", NULL,
};
static const char *const WB_MODES[] = {
    "Auto", "Sunny", "Cloudy", "Office", "Home", NULL,
};

static long index_of(const char *const *names, const char *v)
{
    for (long i = 0; names[i] != NULL; i++) {
        if (strcmp(names[i], v) == 0) {
            return i;
        }
    }
    return -1;   /* unreachable: the registry checked against this same list */
}

static const char *name_at(const char *const *names, int i)
{
    for (int n = 0; names[n] != NULL; n++) {
        if (n == i) {
            return names[n];
        }
    }
    return names[0];   /* a register holding something the list does not name */
}

#define CAM_ENUM(name, field, setter, table)                                   \
    static const char *name##_get(void)                                        \
    {                                                                          \
        sensor_t *s = esp_camera_sensor_get();                                 \
        return name_at(table, s ? (int) s->status.field : 0);                  \
    }                                                                          \
    static esp_err_t name##_set(const char *v, char *err, size_t errlen)       \
    {                                                                          \
        sensor_t *s = esp_camera_sensor_get();                                 \
        if (s == NULL) {                                                       \
            snprintf(err, errlen, "no camera");                                \
            return ESP_FAIL;                                                   \
        }                                                                      \
        if (s->setter(s, (int) index_of(table, v)) < 0) {                      \
            snprintf(err, errlen, "the sensor refused it");                    \
            return ESP_FAIL;                                                   \
        }                                                                      \
        return ESP_OK;                                                         \
    }

CAM_ENUM(special_effect, special_effect, set_special_effect, EFFECTS)
CAM_ENUM(gainceiling,    gainceiling,    set_gainceiling,    CEILINGS)
CAM_ENUM(wb_mode,        wb_mode,        set_wb_mode,        WB_MODES)

/* -- framesize, whose numbers are not its own -- */

/* framesize_t is an enum whose values shift when Espressif inserts a size:
 * esp32-camera 2.1.7 added 128X128 and 320X320 near the front, so everything
 * from QCIF up moved by two and VGA went from 8 to 10. A client carrying the
 * old numbering labels a VGA stream XGA, and asking for what it calls XGA
 * selects something else again.
 *
 * Naming the constants keeps the two in step whichever driver is linked, which
 * differs between the IDF example and the Arduino package today. This used to be
 * shipped to the page as a "10:VGA,12:XGA" string for it to parse; now the wire
 * carries "VGA" and the number never leaves this file. */
static const struct { framesize_t value; const char *name; } FRAMESIZES[] = {
    { FRAMESIZE_QVGA, "QVGA" }, { FRAMESIZE_CIF,  "CIF"  }, { FRAMESIZE_HVGA, "HVGA" },
    { FRAMESIZE_VGA,  "VGA"  }, { FRAMESIZE_SVGA, "SVGA" }, { FRAMESIZE_XGA,  "XGA"  },
    { FRAMESIZE_HD,   "HD"   }, { FRAMESIZE_SXGA, "SXGA" }, { FRAMESIZE_UXGA, "UXGA" },
};
#define FRAMESIZE_COUNT (sizeof(FRAMESIZES) / sizeof(FRAMESIZES[0]))

/* Filled from FRAMESIZES at registration, so the names have one source. A
 * second hand-written list beside the table is the drift this whole change is
 * about. */
static const char *FRAMESIZE_NAMES[FRAMESIZE_COUNT + 1];

static const char *framesize_get(void)
{
    sensor_t *s = esp_camera_sensor_get();
    framesize_t now = s ? s->status.framesize : FRAMESIZE_VGA;
    for (size_t i = 0; i < FRAMESIZE_COUNT; i++) {
        if (FRAMESIZES[i].value == now) {
            return FRAMESIZES[i].name;
        }
    }
    /* A size the sensor was left in that this list does not offer -- possible,
     * since the driver knows more of them than are worth exposing. */
    return "VGA";
}

static esp_err_t framesize_set(const char *v, char *err, size_t errlen)
{
    sensor_t *s = esp_camera_sensor_get();
    if (s == NULL) {
        snprintf(err, errlen, "no camera");
        return ESP_FAIL;
    }
    /* Only meaningful in JPEG mode, and the frame buffers were sized for the
     * mode the camera started in. Saying so beats a silent no-op, which is what
     * the old /control did here. */
    if (s->pixformat != PIXFORMAT_JPEG) {
        snprintf(err, errlen, "only in JPEG mode");
        return ESP_FAIL;
    }
    for (size_t i = 0; i < FRAMESIZE_COUNT; i++) {
        if (strcmp(FRAMESIZES[i].name, v) == 0) {
            if (s->set_framesize(s, FRAMESIZES[i].value) < 0) {
                snprintf(err, errlen, "the sensor refused it");
                return ESP_FAIL;
            }
            return ESP_OK;
        }
    }
    snprintf(err, errlen, "no such size");
    return ESP_FAIL;
}

/* -- the four dependencies, and the two that go the other way -- */

/* Each of these is why refine exists. The page used to hide the dependent
 * control, which leaves someone hunting for a slider that was there a moment
 * ago; greyed with the reason beside it says more.
 *
 * Note the polarity. Two are manual alternatives to an automatic mode and are
 * meaningless while it is on. Two are parameters *of* the mode and are
 * meaningless while it is off. The old page had all four right and the comment
 * above them described only the first kind -- which is how a `depends` field
 * written from that comment would have inverted the other two. */
static void agc_gain_refine(bitbang_setting_view_t *v)
{
    if (agc_get()) {
        v->enabled = false;
        v->why = "automatic gain is on";
    }
}

static void gainceiling_refine(bitbang_setting_view_t *v)
{
    if (!agc_get()) {
        v->enabled = false;
        v->why = "only applies while automatic gain is on";
    }
}

static void aec_value_refine(bitbang_setting_view_t *v)
{
    if (aec_get()) {
        v->enabled = false;
        v->why = "automatic exposure is on";
    }
}

static void wb_mode_refine(bitbang_setting_view_t *v)
{
    if (!awb_gain_get()) {
        v->enabled = false;
        v->why = "only applies while white balance gain is on";
    }
}

/* A master's setter has to say that its dependents changed, or the row that
 * just went inert keeps rendering as live until something else refetches. The
 * whole declaration rather than the group, because it costs one fetch and gets
 * the answer right if a dependent is ever moved to another tab. */
static esp_err_t agc_set_and_tell(bool v, char *err, size_t errlen)
{
    esp_err_t rc = agc_set(v, err, errlen);
    if (rc == ESP_OK) bitbang_settings_invalidate(NULL);
    return rc;
}

static esp_err_t aec_set_and_tell(bool v, char *err, size_t errlen)
{
    esp_err_t rc = aec_set(v, err, errlen);
    if (rc == ESP_OK) bitbang_settings_invalidate(NULL);
    return rc;
}

static esp_err_t awb_gain_set_and_tell(bool v, char *err, size_t errlen)
{
    esp_err_t rc = awb_gain_set(v, err, errlen);
    if (rc == ESP_OK) bitbang_settings_invalidate(NULL);
    return rc;
}

/*
 * One tab, six sections, in the order the ESP32-CAM page has always used -- so
 * the control someone is looking for is where they expect it.
 *
 * Defaults are what camera_init configures, which is what "restore defaults"
 * should mean on this device: VGA, and jpeg_quality 12, which is 52 in the
 * declared scale. The rest have no default here, because the sensor's own
 * power-on values are the driver's business and this table inventing them would
 * make "restore defaults" mean something different from "as the camera starts".
 */
static const bitbang_setting_t CAMERA[] = {
    /* -- Resolution -- */
    {
        .key = "framesize", .type = BITBANG_SETTING_ENUM, .group = GROUP,
        .section = "Resolution", .name = "Frame size",
        .hint = "Pixel size of each frame. Larger costs bandwidth before it "
                "costs the sensor",
        .choices = FRAMESIZE_NAMES, .defval = "VGA",
        .get_str = framesize_get, .set_str = framesize_set,
    },
    {
        .key = "quality", .type = BITBANG_SETTING_INT, .group = GROUP,
        .section = "Resolution", .name = "Quality", .render = "slider",
        .hint = "Higher is better and bigger. The link is usually what runs out "
                "first, not the sensor",
        .min = 1, .max = 60, .step = 1, .defval = "52",
        .get_int = quality_get, .set_int = quality_set,
    },

    /* -- Image -- */
    {
        .key = "brightness", .type = BITBANG_SETTING_INT, .group = GROUP,
        .section = "Image", .name = "Brightness", .render = "slider",
        .min = -2, .max = 2, .step = 1,
        .get_int = brightness_get, .set_int = brightness_set,
    },
    {
        .key = "contrast", .type = BITBANG_SETTING_INT, .group = GROUP,
        .section = "Image", .name = "Contrast", .render = "slider",
        .min = -2, .max = 2, .step = 1,
        .get_int = contrast_get, .set_int = contrast_set,
    },
    {
        .key = "saturation", .type = BITBANG_SETTING_INT, .group = GROUP,
        .section = "Image", .name = "Saturation", .render = "slider",
        .min = -2, .max = 2, .step = 1,
        .get_int = saturation_get, .set_int = saturation_set,
    },
    {
        .key = "special_effect", .type = BITBANG_SETTING_ENUM, .group = GROUP,
        .section = "Image", .name = "Effect", .choices = EFFECTS,
        .get_str = special_effect_get, .set_str = special_effect_set,
    },
    {
        .key = "hmirror", .type = BITBANG_SETTING_BOOL, .group = GROUP,
        .section = "Image", .name = "Mirror",
        .hint = "Flips the image left to right",
        .get_bool = hmirror_get, .set_bool = hmirror_set,
    },
    {
        .key = "vflip", .type = BITBANG_SETTING_BOOL, .group = GROUP,
        .section = "Image", .name = "Flip",
        .hint = "Flips the image top to bottom",
        .get_bool = vflip_get, .set_bool = vflip_set,
    },

    /* -- Exposure -- */
    {
        .key = "aec", .type = BITBANG_SETTING_BOOL, .group = GROUP,
        .section = "Exposure", .name = "Automatic exposure",
        .hint = "Lets the sensor choose the exposure. Turn it off to set "
                "Exposure by hand",
        .get_bool = aec_get, .set_bool = aec_set_and_tell,
    },
    {
        .key = "aec2", .type = BITBANG_SETTING_BOOL, .group = GROUP,
        .section = "Exposure", .name = "Night mode",
        .hint = "A second exposure algorithm that reaches longer exposures "
                "in low light",
        .get_bool = aec2_get, .set_bool = aec2_set,
    },
    {
        .key = "ae_level", .type = BITBANG_SETTING_INT, .group = GROUP,
        .section = "Exposure", .name = "Exposure level", .render = "slider",
        .hint = "Biases the sensor's chosen exposure brighter or darker. Does "
                "nothing while automatic exposure is off",
        .min = -2, .max = 2, .step = 1,
        .get_int = ae_level_get, .set_int = ae_level_set,
    },
    {
        .key = "aec_value", .type = BITBANG_SETTING_INT, .group = GROUP,
        .section = "Exposure", .name = "Exposure", .render = "slider",
        .hint = "Exposure held by hand. Longer is brighter and blurs movement "
                "more",
        .min = 0, .max = 1200, .step = 1,
        .get_int = aec_value_get, .set_int = aec_value_set,
        .refine = aec_value_refine,
    },

    /* -- Gain -- */
    {
        .key = "agc", .type = BITBANG_SETTING_BOOL, .group = GROUP,
        .section = "Gain", .name = "Automatic gain",
        .hint = "Lets the sensor choose the gain. Turn it off to set Gain by hand",
        .get_bool = agc_get, .set_bool = agc_set_and_tell,
    },
    {
        .key = "agc_gain", .type = BITBANG_SETTING_INT, .group = GROUP,
        .section = "Gain", .name = "Gain", .render = "slider",
        .hint = "Amplification applied to the sensor's signal. More is brighter "
                "and noisier",
        .min = 0, .max = 30, .step = 1,
        .get_int = agc_gain_get, .set_int = agc_gain_set,
        .refine = agc_gain_refine,
    },
    {
        .key = "gainceiling", .type = BITBANG_SETTING_ENUM, .group = GROUP,
        .section = "Gain", .name = "Gain ceiling", .choices = CEILINGS,
        .hint = "How far automatic gain may go before it stops. Higher sees "
                "better in the dark and looks grainier",
        .get_str = gainceiling_get, .set_str = gainceiling_set,
        .refine = gainceiling_refine,
    },

    /* -- White balance -- */
    {
        .key = "awb", .type = BITBANG_SETTING_BOOL, .group = GROUP,
        .section = "White balance", .name = "Automatic white balance",
        .hint = "Corrects the color cast of whatever light you are in",
        .get_bool = awb_get, .set_bool = awb_set,
    },
    {
        .key = "awb_gain", .type = BITBANG_SETTING_BOOL, .group = GROUP,
        .section = "White balance", .name = "White balance gain",
        .hint = "Lets white balance move the per-channel gains, and is what the "
                "Mode presets act on",
        .get_bool = awb_gain_get, .set_bool = awb_gain_set_and_tell,
    },
    {
        .key = "wb_mode", .type = BITBANG_SETTING_ENUM, .group = GROUP,
        .section = "White balance", .name = "Mode", .choices = WB_MODES,
        .hint = "A named light source to assume instead of working it out",
        .get_str = wb_mode_get, .set_str = wb_mode_set,
        .refine = wb_mode_refine,
    },

    /* -- Correction -- */
    {
        .key = "bpc", .type = BITBANG_SETTING_BOOL, .group = GROUP,
        .section = "Correction", .name = "Black pixel correction",
        .hint = "Hides pixels the sensor reports as permanently dark",
        .get_bool = bpc_get, .set_bool = bpc_set,
    },
    {
        .key = "wpc", .type = BITBANG_SETTING_BOOL, .group = GROUP,
        .section = "Correction", .name = "White pixel correction",
        .hint = "Hides pixels the sensor reports as permanently lit",
        .get_bool = wpc_get, .set_bool = wpc_set,
    },
    {
        .key = "raw_gma", .type = BITBANG_SETTING_BOOL, .group = GROUP,
        .section = "Correction", .name = "Gamma correction",
        .hint = "Maps the sensor's linear output to what an eye expects. "
                "Off looks flat and dark",
        .get_bool = raw_gma_get, .set_bool = raw_gma_set,
    },
    {
        .key = "lenc", .type = BITBANG_SETTING_BOOL, .group = GROUP,
        .section = "Correction", .name = "Lens correction",
        .hint = "Brightens the corners, which this lens darkens",
        .get_bool = lenc_get, .set_bool = lenc_set,
    },
    {
        .key = "dcw", .type = BITBANG_SETTING_BOOL, .group = GROUP,
        .section = "Correction", .name = "Downsize cropping",
        .hint = "Scales the sensor's full frame down rather than cropping "
                "to the middle of it",
        .get_bool = dcw_get, .set_bool = dcw_set,
    },
    {
        .key = "colorbar", .type = BITBANG_SETTING_BOOL, .group = GROUP,
        .section = "Correction", .name = "Test pattern",
        .hint = "Replaces the picture with the sensor's own test bars. Tells a "
                "camera fault from a transport one",
        .get_bool = colorbar_get, .set_bool = colorbar_set,
    },
};

esp_err_t camera_settings_register(void)
{
    for (size_t i = 0; i < FRAMESIZE_COUNT; i++) {
        FRAMESIZE_NAMES[i] = FRAMESIZES[i].name;
    }
    FRAMESIZE_NAMES[FRAMESIZE_COUNT] = NULL;

    ESP_LOGI(TAG, "%u sensor controls", (unsigned) (sizeof(CAMERA) / sizeof(CAMERA[0])));
    return bitbang_settings_register(CAMERA, sizeof(CAMERA) / sizeof(CAMERA[0]));
}
