#include <ApplicationServices/ApplicationServices.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/hid/IOHIDKeys.h>
#include <IOKit/hidsystem/IOHIDLib.h>
#include <IOKit/hid/IOHIDManager.h>
#include <IOKit/hid/IOHIDUsageTables.h>
#include <mach/mach_time.h>
#include <dispatch/dispatch.h>

#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "config.h"
#include "edge_pressure_client.h"
#include "pointer_rebound.h"
#include "trackpoint_scroll/engine.h"
#include "trackpoint_scroll/profiles.h"

#define DEFAULT_VENDOR_ID  0x5859
#define DEFAULT_PRODUCT_ID 0x0001
#define MIDDLE_BUTTON_USAGE 3
#define TPSC_SCROLL_REWRITE_QUEUE_CAPACITY 2048
#define TPSC_TICK_TIMING_CAPACITY 4096
#define TPSC_TICK_TIMING_WINDOW_US 5000000

struct tpsc_scroll_rewrite {
    double horizontal;
    double vertical;
};

struct tick_timing {
    uint64_t intervals_us[TPSC_TICK_TIMING_CAPACITY];
    uint64_t lateness_us[TPSC_TICK_TIMING_CAPACITY];
    uint64_t callback_us[TPSC_TICK_TIMING_CAPACITY];
    uint64_t hid_intervals_us[TPSC_TICK_TIMING_CAPACITY];
    uint64_t idle_gaps_us[TPSC_TICK_TIMING_CAPACITY];
    size_t count;
    size_t interval_count;
    size_t hid_interval_count;
    size_t idle_gap_count;
    uint64_t logical_ticks;
    uint64_t catchup_callbacks;
    uint32_t max_catchup_ticks;
    uint64_t window_start_us;
    uint64_t last_callback_us;
    uint64_t last_hid_report_us;
    uint64_t scheduled_deadline_us;
    bool interval_chain_active;
    bool enabled;
};

struct app {
    IOHIDManagerRef hid_manager;
    CFMachPortRef event_tap;
    CFRunLoopSourceRef event_tap_source;
    dispatch_source_t tick_source;
    bool tick_scheduled;
    uint64_t next_tick_deadline_us;
    struct tick_timing tick_timing;

    struct tpsc_profile profile;
    struct tpsc_engine *engine;

    uint32_t vendor_id;
    uint32_t product_id;
    double scroll_scale;
    double x_sign;
    double y_sign;
    double point_remainder_x;
    double point_remainder_y;
    CGPoint scroll_anchor;

    struct tpsc_scroll_rewrite
        scroll_rewrite_queue[TPSC_SCROLL_REWRITE_QUEUE_CAPACITY];
    size_t scroll_rewrite_head;
    size_t scroll_rewrite_count;

    bool seize;
    bool edge_pressure_helper;
    bool verbose;
    bool suppress_middle_click;
    bool system_natural_scroll;
    CGEventTapLocation scroll_rewrite_tap_location;
    bool middle_down;
    bool left_down;
    bool right_down;
    bool target_present;
    bool have_scroll_anchor;

};

static mach_timebase_info_data_t g_timebase;

static void scroll_rewrite_clear(struct app *app);
static int arm_tick_timer(struct app *app);
static int schedule_tick_deadline(struct app *app);
static void cancel_tick_timer(struct app *app);
static void tick_timing_reset(struct app *app, uint64_t now);
static void tick_timing_record(struct app *app, uint64_t started,
                               uint64_t finished, uint64_t deadline);
static void tick_timing_record_hid(struct app *app, uint64_t report_time);

static uint64_t
mach_ticks_to_us(uint64_t ticks)
{
    long double nanos = (long double)ticks * (long double)g_timebase.numer /
                        (long double)g_timebase.denom;
    return (uint64_t)(nanos / 1000.0L);
}

static uint64_t
now_us(void)
{
    return mach_ticks_to_us(mach_absolute_time());
}


static int
compare_u64(const void *left, const void *right)
{
    uint64_t a = *(const uint64_t *)left;
    uint64_t b = *(const uint64_t *)right;

    return (a > b) - (a < b);
}

static uint64_t
timing_percentile(const uint64_t *values, size_t count, unsigned percentile)
{
    size_t index;

    if (count == 0)
        return 0;
    index = ((count * percentile) + 99) / 100;
    if (index == 0)
        index = 1;
    if (index > count)
        index = count;
    return values[index - 1];
}

static void
tick_timing_reset(struct app *app, uint64_t now)
{
    struct tick_timing *stats = &app->tick_timing;

    if (!stats->enabled)
        return;
    stats->count = 0;
    stats->interval_count = 0;
    stats->hid_interval_count = 0;
    stats->idle_gap_count = 0;
    stats->logical_ticks = 0;
    stats->catchup_callbacks = 0;
    stats->max_catchup_ticks = 0;
    stats->window_start_us = now;
    stats->last_callback_us = 0;
    stats->last_hid_report_us = 0;
    stats->scheduled_deadline_us = 0;
    stats->interval_chain_active = false;
}

static void
tick_timing_record(struct app *app, uint64_t started,
                   uint64_t finished, uint64_t deadline)
{
    struct tick_timing *stats = &app->tick_timing;
    uint64_t interval = 0;
    uint64_t lateness = started > deadline ? started - deadline : 0;
    uint64_t duration = finished - started;
    uint64_t elapsed;

    if (!stats->enabled)
        return;

    if (stats->interval_chain_active && stats->last_callback_us != 0 &&
        stats->interval_count < TPSC_TICK_TIMING_CAPACITY) {
        interval = started - stats->last_callback_us;
        stats->intervals_us[stats->interval_count++] = interval;
    }
    if (stats->interval_chain_active)
        stats->last_callback_us = started;

    if (stats->count < TPSC_TICK_TIMING_CAPACITY) {
        size_t i = stats->count++;
        stats->lateness_us[i] = lateness;
        stats->callback_us[i] = duration;
    }

    elapsed = finished - stats->window_start_us;
    if (elapsed < TPSC_TICK_TIMING_WINDOW_US || stats->count == 0)
        return;

    qsort(stats->intervals_us, stats->interval_count,
          sizeof(stats->intervals_us[0]), compare_u64);
    qsort(stats->hid_intervals_us, stats->hid_interval_count,
          sizeof(stats->hid_intervals_us[0]), compare_u64);
    qsort(stats->idle_gaps_us, stats->idle_gap_count,
          sizeof(stats->idle_gaps_us[0]), compare_u64);
    qsort(stats->lateness_us, stats->count,
          sizeof(stats->lateness_us[0]), compare_u64);
    qsort(stats->callback_us, stats->count,
          sizeof(stats->callback_us[0]), compare_u64);

    {
        uint64_t interval_sum = 0;
        uint64_t callback_sum = 0;
        uint64_t hid_interval_sum = 0;
        uint64_t idle_gap_sum = 0;
        size_t i;

        for (i = 0; i < stats->interval_count; i++)
            interval_sum += stats->intervals_us[i];
        for (i = 0; i < stats->count; i++)
            callback_sum += stats->callback_us[i];
        for (i = 0; i < stats->hid_interval_count; i++)
            hid_interval_sum += stats->hid_intervals_us[i];
        for (i = 0; i < stats->idle_gap_count; i++)
            idle_gap_sum += stats->idle_gaps_us[i];

        fprintf(stderr,
                "trackpoint: tick timing (%0.1fs): callbacks=%zu rate=%0.1f/s "
                "interval_us[mean/p50/p95/p99/max]=%0.1f/%" PRIu64
                "/%" PRIu64 "/%" PRIu64 "/%" PRIu64
                " late_us[p95/p99/max]=%" PRIu64 "/%" PRIu64 "/%" PRIu64
                " callback_us[mean/p95/p99/max]=%0.1f/%" PRIu64
                "/%" PRIu64 "/%" PRIu64
                " chain_intervals=%zu hid_gap_us[mean/p95/p99/max]=%0.1f/%" PRIu64
                "/%" PRIu64 "/%" PRIu64
                " idle_gap_us[count/mean/p95/max]=%zu/%0.1f/%" PRIu64
                "/%" PRIu64
                " logical_ticks=%" PRIu64 " catchup_callbacks=%" PRIu64
                " max_catchup_ticks=%" PRIu32 "\n",
                (double)elapsed / 1000000.0,
                stats->count,
                (double)stats->count * 1000000.0 / (double)elapsed,
                stats->interval_count ? (double)interval_sum / (double)stats->interval_count : 0.0,
                timing_percentile(stats->intervals_us, stats->interval_count, 50),
                timing_percentile(stats->intervals_us, stats->interval_count, 95),
                timing_percentile(stats->intervals_us, stats->interval_count, 99),
                stats->interval_count ? stats->intervals_us[stats->interval_count - 1] : 0,
                timing_percentile(stats->lateness_us, stats->count, 95),
                timing_percentile(stats->lateness_us, stats->count, 99),
                stats->lateness_us[stats->count - 1],
                (double)callback_sum / (double)stats->count,
                timing_percentile(stats->callback_us, stats->count, 95),
                timing_percentile(stats->callback_us, stats->count, 99),
                stats->callback_us[stats->count - 1],
                stats->interval_count,
                stats->hid_interval_count
                    ? (double)hid_interval_sum / (double)stats->hid_interval_count : 0.0,
                timing_percentile(stats->hid_intervals_us, stats->hid_interval_count, 95),
                timing_percentile(stats->hid_intervals_us, stats->hid_interval_count, 99),
                stats->hid_interval_count
                    ? stats->hid_intervals_us[stats->hid_interval_count - 1] : 0,
                stats->idle_gap_count,
                stats->idle_gap_count
                    ? (double)idle_gap_sum / (double)stats->idle_gap_count : 0.0,
                timing_percentile(stats->idle_gaps_us, stats->idle_gap_count, 95),
                stats->idle_gap_count
                    ? stats->idle_gaps_us[stats->idle_gap_count - 1] : 0,
                stats->logical_ticks,
                stats->catchup_callbacks,
                stats->max_catchup_ticks);
    }

    stats->count = 0;
    stats->interval_count = 0;
    stats->hid_interval_count = 0;
    stats->idle_gap_count = 0;
    stats->logical_ticks = 0;
    stats->catchup_callbacks = 0;
    stats->max_catchup_ticks = 0;
    stats->window_start_us = finished;
}


static void
tick_timing_record_hid(struct app *app, uint64_t report_time)
{
    struct tick_timing *stats = &app->tick_timing;

    if (!stats->enabled)
        return;
    if (stats->last_hid_report_us != 0 &&
        stats->hid_interval_count < TPSC_TICK_TIMING_CAPACITY) {
        stats->hid_intervals_us[stats->hid_interval_count++] =
            report_time - stats->last_hid_report_us;
    }
    stats->last_hid_report_us = report_time;
}

static bool
system_natural_scroll_enabled(void)
{
    CFTypeRef value;
    bool enabled = false;

    value = CFPreferencesCopyValue(
        CFSTR("com.apple.swipescrolldirection"),
        kCFPreferencesAnyApplication,
        kCFPreferencesCurrentUser,
        kCFPreferencesAnyHost);
    if (!value)
        return false;

    if (CFGetTypeID(value) == CFBooleanGetTypeID())
        enabled = CFBooleanGetValue((CFBooleanRef)value);

    CFRelease(value);
    return enabled;
}

static bool
current_cursor_position(CGPoint *position)
{
    CGEventRef event = CGEventCreate(NULL);

    if (!event)
        return false;
    *position = CGEventGetLocation(event);
    CFRelease(event);
    return true;
}

static const char *
hid_access_name(IOHIDAccessType access)
{
    switch (access) {
    case kIOHIDAccessTypeGranted:
        return "granted";
    case kIOHIDAccessTypeDenied:
        return "denied";
    case kIOHIDAccessTypeUnknown:
        return "unknown";
    default:
        return "unexpected";
    }
}

struct privacy_access {
    IOHIDAccessType listen;
    bool cg_post;
    bool ax_trusted;
};

static struct privacy_access
check_privacy_access(bool request)
{
    struct privacy_access access;

    /*
     * Protected HID input, Quartz PostEvent and AX trust are distinct.
     * Only the explicitly invoked --request-permissions mode may prompt.
     * A background LaunchAgent must remain non-interactive even when
     * launchd restarts it after another failure.
     */
    access.listen = IOHIDCheckAccess(kIOHIDRequestTypeListenEvent);
    if (request && access.listen != kIOHIDAccessTypeGranted) {
        (void)IOHIDRequestAccess(kIOHIDRequestTypeListenEvent);
        access.listen = IOHIDCheckAccess(kIOHIDRequestTypeListenEvent);
    }

    access.cg_post = CGPreflightPostEventAccess();
    if (request && !access.cg_post) {
        (void)CGRequestPostEventAccess();
        access.cg_post = CGPreflightPostEventAccess();
    }

    access.ax_trusted = AXIsProcessTrusted();
    if (request && !access.ax_trusted) {
        const void *keys[] = { kAXTrustedCheckOptionPrompt };
        const void *values[] = { kCFBooleanTrue };
        CFDictionaryRef options = CFDictionaryCreate(
            kCFAllocatorDefault,
            keys, values, 1,
            &kCFTypeDictionaryKeyCallBacks,
            &kCFTypeDictionaryValueCallBacks);
        if (options) {
            (void)AXIsProcessTrustedWithOptions(options);
            CFRelease(options);
            access.ax_trusted = AXIsProcessTrusted();
        }
    }

    fprintf(stderr,
            "trackpoint: privacy input-monitoring=%s "
            "cg-post-event=%s ax-trusted=%s\n",
            hid_access_name(access.listen),
            access.cg_post ? "granted" : "denied",
            access.ax_trusted ? "yes" : "no");

    if (access.listen != kIOHIDAccessTypeGranted) {
        fprintf(stderr,
                "trackpoint: Input Monitoring is required to seize/read the "
                "TrackPoint; use --request-permissions and approve the "
                "installed app in System Settings.\n");
    }
    if (!access.cg_post) {
        fprintf(stderr,
                "trackpoint: CoreGraphics PostEvent access is required for "
                "the active scroll rewrite tap; use --request-permissions.\n");
    }
    if (!access.ax_trusted) {
        fprintf(stderr,
                "trackpoint: Accessibility trust is not currently active for "
                "this process; use --request-permissions once, then "
                "restart the agent after granting it.\n");
    }
    return access;
}

static void
usage(const char *argv0)
{
    fprintf(stderr,
            "usage: %s [options]\n"
            "  --config PATH           config file (default ~/.config/macOS-trackpoint-scroll.conf)\n"
            "  --vendor HEX            HID vendor id (default 5859)\n"
            "  --product HEX           HID product id (default 0001)\n"
            "  --scroll-scale N        macOS pixel scaling (default/config 8.0)\n"
            "  --invert-x              reverse horizontal scroll direction\n"
            "  --invert-y              reverse vertical scroll direction\n"
            "  --allow-middle-click    do not suppress Quartz middle clicks\n"
            "  --seize                 exclusively claim the HID device\n"
            "  --edge-pressure-helper  route seized pointer/buttons/scroll through virtual HID\n"
            "  --verbose               print device/gesture diagnostics\n"
            "  --timing-stats          report active tick cadence/jitter every 5 seconds\n"
            "  --request-permissions   explicitly register/request macOS privacy grants once\n"
            "  --help                  show this text\n",
            argv0);
}

static bool
parse_u32_hex(const char *s, uint32_t *out)
{
    char *end = NULL;
    unsigned long value;

    errno = 0;
    value = strtoul(s, &end, 16);
    if (errno || !end || *end != '\0' || value > UINT32_MAX)
        return false;
    *out = (uint32_t)value;
    return true;
}

static bool
parse_double(const char *s, double *out)
{
    char *end = NULL;
    double value;

    errno = 0;
    value = strtod(s, &end);
    if (errno || !end || *end != '\0' || !isfinite(value))
        return false;
    *out = value;
    return true;
}

static const char *
config_path_from_args(int argc, char **argv, char *buffer, unsigned long size)
{
    const char *path = macos_trackpoint_default_config_path(buffer, size);
    int i;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--config") == 0 && i + 1 < argc)
            path = argv[++i];
    }
    return path;
}

static int
parse_args(struct app *app, int argc, char **argv)
{
    int i;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0) {
            usage(argv[0]);
            exit(0);
        } else if (strcmp(argv[i], "--verbose") == 0) {
            app->verbose = true;
        } else if (strcmp(argv[i], "--timing-stats") == 0) {
            app->tick_timing.enabled = true;
        } else if (strcmp(argv[i], "--seize") == 0) {
            app->seize = true;
        } else if (strcmp(argv[i], "--edge-pressure-helper") == 0) {
            app->edge_pressure_helper = true;
        } else if (strcmp(argv[i], "--allow-middle-click") == 0) {
            app->suppress_middle_click = false;
        } else if (strcmp(argv[i], "--invert-x") == 0) {
            app->x_sign *= -1.0;
        } else if (strcmp(argv[i], "--invert-y") == 0) {
            app->y_sign *= -1.0;
        } else if (strcmp(argv[i], "--config") == 0 && i + 1 < argc) {
            i++;
        } else if (strcmp(argv[i], "--vendor") == 0 && i + 1 < argc) {
            if (!parse_u32_hex(argv[++i], &app->vendor_id))
                return -1;
        } else if (strcmp(argv[i], "--product") == 0 && i + 1 < argc) {
            if (!parse_u32_hex(argv[++i], &app->product_id))
                return -1;
        } else if (strcmp(argv[i], "--scroll-scale") == 0 && i + 1 < argc) {
            if (!parse_double(argv[++i], &app->scroll_scale) ||
                app->scroll_scale <= 0.0)
                return -1;
        } else {
            return -1;
        }
    }

    return 0;
}

static CFMutableDictionaryRef
matching_dictionary(const struct app *app)
{
    CFMutableDictionaryRef dict;
    CFNumberRef vendor;
    CFNumberRef product;
    CFNumberRef usage_page;
    CFNumberRef usage;
    int v = (int)app->vendor_id;
    int p = (int)app->product_id;
    int up = kHIDPage_GenericDesktop;
    int u = kHIDUsage_GD_Mouse;

    dict = CFDictionaryCreateMutable(kCFAllocatorDefault, 0,
                                     &kCFTypeDictionaryKeyCallBacks,
                                     &kCFTypeDictionaryValueCallBacks);
    if (!dict)
        return NULL;

    vendor = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &v);
    product = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &p);
    usage_page = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &up);
    usage = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &u);
    if (!vendor || !product || !usage_page || !usage) {
        if (vendor) CFRelease(vendor);
        if (product) CFRelease(product);
        if (usage_page) CFRelease(usage_page);
        if (usage) CFRelease(usage);
        CFRelease(dict);
        return NULL;
    }

    CFDictionarySetValue(dict, CFSTR(kIOHIDVendorIDKey), vendor);
    CFDictionarySetValue(dict, CFSTR(kIOHIDProductIDKey), product);
    CFDictionarySetValue(dict, CFSTR(kIOHIDPrimaryUsagePageKey), usage_page);
    CFDictionarySetValue(dict, CFSTR(kIOHIDPrimaryUsageKey), usage);

    CFRelease(vendor);
    CFRelease(product);
    CFRelease(usage_page);
    CFRelease(usage);
    return dict;
}

static void
print_cf_string_property(IOHIDDeviceRef device, CFStringRef key)
{
    CFTypeRef value = IOHIDDeviceGetProperty(device, key);
    char buffer[512];

    if (!value || CFGetTypeID(value) != CFStringGetTypeID())
        return;
    if (CFStringGetCString((CFStringRef)value, buffer, sizeof(buffer),
                           kCFStringEncodingUTF8))
        fprintf(stderr, "%s", buffer);
}

static void
device_matched(void *context, IOReturn result, void *sender,
               IOHIDDeviceRef device)
{
    struct app *app = context;
    (void)result;
    (void)sender;

    app->target_present = true;
    fprintf(stderr, "trackpoint: matched HID device ");
    print_cf_string_property(device, CFSTR(kIOHIDProductKey));
    fprintf(stderr, " (vid=%04x pid=%04x)%s\n",
            app->vendor_id, app->product_id,
            app->seize ? " [seized]" : "");
}

static void
device_removed(void *context, IOReturn result, void *sender,
               IOHIDDeviceRef device)
{
    struct app *app = context;
    (void)result;
    (void)sender;
    (void)device;

    app->target_present = false;
    cancel_tick_timer(app);
    if (app->edge_pressure_helper &&
        (app->middle_down || app->left_down || app->right_down))
        (void)tpsc_edge_pressure_post_state(0, 0, 0);
    app->middle_down = false;
    app->left_down = false;
    app->right_down = false;
    app->have_scroll_anchor = false;
    app->point_remainder_x = 0.0;
    app->point_remainder_y = 0.0;
    scroll_rewrite_clear(app);
    (void)tpsc_engine_end(app->engine, now_us());
    fprintf(stderr, "trackpoint: target HID device removed\n");
}

static int32_t
take_point_delta(double value, double *remainder)
{
    double total = *remainder + value;
    double integral = trunc(total);

    if (integral > (double)INT32_MAX)
        integral = (double)INT32_MAX;
    else if (integral < (double)INT32_MIN)
        integral = (double)INT32_MIN;

    *remainder = total - integral;
    return (int32_t)integral;
}

static uint32_t vhid_button_mask(const struct app *app);

static void
scroll_rewrite_clear(struct app *app)
{
    app->scroll_rewrite_head = 0;
    app->scroll_rewrite_count = 0;
}

static bool
scroll_rewrite_push(struct app *app, double horizontal, double vertical)
{
    size_t index;

    if (app->scroll_rewrite_count >= TPSC_SCROLL_REWRITE_QUEUE_CAPACITY)
        return false;

    index = (app->scroll_rewrite_head + app->scroll_rewrite_count) %
            TPSC_SCROLL_REWRITE_QUEUE_CAPACITY;
    app->scroll_rewrite_queue[index].horizontal = horizontal;
    app->scroll_rewrite_queue[index].vertical = vertical;
    app->scroll_rewrite_count++;
    return true;
}

static bool
scroll_rewrite_pop(struct app *app, struct tpsc_scroll_rewrite *out)
{
    if (app->scroll_rewrite_count == 0)
        return false;

    *out = app->scroll_rewrite_queue[app->scroll_rewrite_head];
    app->scroll_rewrite_head =
        (app->scroll_rewrite_head + 1) % TPSC_SCROLL_REWRITE_QUEUE_CAPACITY;
    app->scroll_rewrite_count--;
    return true;
}

static void
scroll_rewrite_undo_last_push(struct app *app)
{
    if (app->scroll_rewrite_count > 0)
        app->scroll_rewrite_count--;
}

static int32_t
scroll_carrier_sign(double value)
{
    return value > 0.0 ? 1 : (value < 0.0 ? -1 : 0);
}

static void
post_scroll(struct app *app, double vertical, double horizontal)
{
    CGEventRef event;
    int32_t point_vertical;
    int32_t point_horizontal;

    if (vertical == 0.0 && horizontal == 0.0)
        return;

    if (app->edge_pressure_helper) {
        double system_sign = app->system_natural_scroll ? 1.0 : -1.0;

        {
            /*
             * Use a unit VHID wheel report only as a hardware-class carrier.
             * The corresponding Quartz event is rewritten in the event tap
             * with the exact floating-point core output, after macOS has
             * applied its conventional wheel acceleration.
             */
            point_vertical = scroll_carrier_sign(system_sign * vertical);
            point_horizontal = scroll_carrier_sign(system_sign * horizontal);

            if (!scroll_rewrite_push(app, horizontal, vertical)) {
                fprintf(stderr,
                        "trackpoint: scroll rewrite queue overflow; "
                        "dropping scroll tick\n");
                return;
            }


            if (!tpsc_edge_pressure_post_report(
                    0, 0, point_vertical, point_horizontal,
                    vhid_button_mask(app))) {
                scroll_rewrite_undo_last_push(app);
                fprintf(stderr,
                        "trackpoint: virtual-HID scroll forwarding failed\n");
            }
            return;
        }

        return;
    }

    point_vertical = take_point_delta(vertical, &app->point_remainder_y);
    point_horizontal = take_point_delta(horizontal, &app->point_remainder_x);

    event = CGEventCreateScrollWheelEvent(NULL, kCGScrollEventUnitPixel,
                                          2, point_vertical, point_horizontal);
    if (!event)
        return;

    CGEventSetIntegerValueField(event, kCGScrollWheelEventIsContinuous, 1);
    CGEventSetDoubleValueField(event, kCGScrollWheelEventFixedPtDeltaAxis1,
                               vertical);
    CGEventSetDoubleValueField(event, kCGScrollWheelEventFixedPtDeltaAxis2,
                               horizontal);
    CGEventSetIntegerValueField(event, kCGScrollWheelEventPointDeltaAxis1,
                                point_vertical);
    CGEventSetIntegerValueField(event, kCGScrollWheelEventPointDeltaAxis2,
                                point_horizontal);

    CGEventPost(kCGHIDEventTap, event);
    CFRelease(event);
}

static void
post_button(CGEventType type, CGMouseButton button)
{
    CGEventRef current = CGEventCreate(NULL);
    CGEventRef event;
    CGPoint position;

    if (!current)
        return;
    position = CGEventGetLocation(current);
    CFRelease(current);

    event = CGEventCreateMouseEvent(NULL, type, position, button);
    if (!event)
        return;
    CGEventPost(kCGHIDEventTap, event);
    CFRelease(event);
}

static uint32_t
vhid_button_mask(const struct app *app)
{
    uint32_t buttons = 0;

    if (app->left_down)
        buttons |= 1u << 0;
    if (app->right_down)
        buttons |= 1u << 1;
    if (!app->suppress_middle_click && app->middle_down)
        buttons |= 1u << 2;
    return buttons;
}

static void
post_relative_motion(int64_t dx, int64_t dy, struct app *app)
{
    if (app->edge_pressure_helper) {

        if (!tpsc_edge_pressure_post_state(dx, dy, vhid_button_mask(app)))
            fprintf(stderr,
                    "trackpoint: virtual-HID pointer forwarding failed\n");
        return;
    }

    CGEventRef current = CGEventCreate(NULL);
    CGEventRef event;
    CGPoint position;
    CGEventType type = kCGEventMouseMoved;
    CGMouseButton button = kCGMouseButtonLeft;

    if (!current)
        return;
    position = CGEventGetLocation(current);
    CFRelease(current);

    position.x += (double)dx;
    position.y += (double)dy;

    if (app->left_down) {
        type = kCGEventLeftMouseDragged;
        button = kCGMouseButtonLeft;
    } else if (app->right_down) {
        type = kCGEventRightMouseDragged;
        button = kCGMouseButtonRight;
    }

    event = CGEventCreateMouseEvent(NULL, type, position, button);
    if (!event)
        return;
    CGEventSetIntegerValueField(event, kCGMouseEventDeltaX, dx);
    CGEventSetIntegerValueField(event, kCGMouseEventDeltaY, dy);


    CGEventPost(kCGHIDEventTap, event);
    CFRelease(event);
}

static void
middle_transition(struct app *app, bool down, uint64_t time_us)
{
    int status;

    if (down == app->middle_down)
        return;

    app->middle_down = down;
    if (down)
        tick_timing_reset(app, time_us);
    app->point_remainder_x = 0.0;
    app->point_remainder_y = 0.0;
    scroll_rewrite_clear(app);
    if (down) {
        app->have_scroll_anchor = current_cursor_position(&app->scroll_anchor);
        status = tpsc_engine_begin(app->engine, time_us);
    } else {
        cancel_tick_timer(app);
        app->have_scroll_anchor = false;
        status = tpsc_engine_end(app->engine, time_us);
    }

    if (status != TPSC_OK)
        fprintf(stderr, "trackpoint: core gesture transition failed: %d\n", status);
    else if (app->verbose)
        fprintf(stderr, "trackpoint: middle %s at %" PRIu64 " us\n",
                down ? "down" : "up", time_us);
}

static void
handle_button(struct app *app, uint32_t usage, bool down, uint64_t time_us)
{
    if (usage == MIDDLE_BUTTON_USAGE) {
        middle_transition(app, down, time_us);
        if (app->seize && !app->suppress_middle_click) {
            if (app->edge_pressure_helper) {
                if (!tpsc_edge_pressure_post_state(
                        0, 0, vhid_button_mask(app)))
                    fprintf(stderr,
                            "trackpoint: virtual-HID button forwarding failed\n");
            } else {
                post_button(down ? kCGEventOtherMouseDown : kCGEventOtherMouseUp,
                            kCGMouseButtonCenter);
            }
        }
        return;
    }

    if (!app->seize)
        return;

    if (usage == 1) {
        app->left_down = down;
        if (app->edge_pressure_helper) {
            if (!tpsc_edge_pressure_post_state(0, 0,
                                                vhid_button_mask(app)))
                fprintf(stderr,
                        "trackpoint: virtual-HID button forwarding failed\n");
        } else {
            post_button(down ? kCGEventLeftMouseDown : kCGEventLeftMouseUp,
                        kCGMouseButtonLeft);
        }
    } else if (usage == 2) {
        app->right_down = down;
        if (app->edge_pressure_helper) {
            if (!tpsc_edge_pressure_post_state(0, 0,
                                                vhid_button_mask(app)))
                fprintf(stderr,
                        "trackpoint: virtual-HID button forwarding failed\n");
        } else {
            post_button(down ? kCGEventRightMouseDown : kCGEventRightMouseUp,
                        kCGMouseButtonRight);
        }
    }
}

static void
handle_motion(struct app *app, uint32_t usage, int64_t value, uint64_t time_us)
{
    struct tpsc_vec delta = {0.0, 0.0};
    int status;

    if (value == 0)
        return;

    if (!app->middle_down) {
        if (app->seize) {
            if (usage == kHIDUsage_GD_X)
                post_relative_motion(value, 0, app);
            else if (usage == kHIDUsage_GD_Y)
                post_relative_motion(0, value, app);
        }
        return;
    }

    if (usage == kHIDUsage_GD_X)
        delta.x = (double)value;
    else if (usage == kHIDUsage_GD_Y)
        delta.y = (double)value;
    else
        return;

    tick_timing_record_hid(app, time_us);
    status = tpsc_engine_feed(app->engine, time_us, delta);
    if (status != TPSC_OK) {
        fprintf(stderr, "trackpoint: core feed failed: %d\n", status);
    } else {
        if (arm_tick_timer(app) != 0)
            fprintf(stderr, "trackpoint: cannot arm scroll tick timer\n");
        if (app->verbose)
            fprintf(stderr, "trackpoint: raw %c=%" PRId64 " at %" PRIu64 " us\n",
                    usage == kHIDUsage_GD_X ? 'x' : 'y', value, time_us);
    }
}

static void
input_value(void *context, IOReturn result, void *sender, IOHIDValueRef value)
{
    struct app *app = context;
    IOHIDElementRef element;
    uint32_t page;
    uint32_t usage;
    int64_t integer_value;
    uint64_t time_us;

    (void)result;
    (void)sender;

    element = IOHIDValueGetElement(value);
    if (!element)
        return;

    page = IOHIDElementGetUsagePage(element);
    usage = IOHIDElementGetUsage(element);
    integer_value = IOHIDValueGetIntegerValue(value);
    time_us = mach_ticks_to_us(IOHIDValueGetTimeStamp(value));

    if (page == kHIDPage_GenericDesktop &&
        (usage == kHIDUsage_GD_X || usage == kHIDUsage_GD_Y)) {
        handle_motion(app, usage, integer_value, time_us);
    } else if (page == kHIDPage_Button) {
        handle_button(app, usage, integer_value != 0, time_us);
    }
}

static void
tick_callback(void *context)
{
    struct app *app = context;
    struct tpsc_vec output = { 0.0, 0.0 };
    uint64_t callback_started_us = now_us();
    uint64_t deadline_us = app->next_tick_deadline_us;
    uint64_t next_deadline_us = deadline_us;
    uint64_t interval_us = (uint64_t)tpsc_engine_tick_us(app->engine);
    uint64_t finished_us;
    uint32_t logical_ticks = 0;
    bool rearm;
    int status;

    /* The dispatch source is one-shot; disarm before doing engine work. */
    app->tick_scheduled = false;
    dispatch_source_set_timer(app->tick_source, DISPATCH_TIME_FOREVER,
                              DISPATCH_TIME_FOREVER, 0);

    if (!app->middle_down || !tpsc_engine_needs_ticks(app->engine)) {
        app->tick_timing.interval_chain_active = false;
        return;
    }

    /*
     * Advance every logical engine slot whose deadline has elapsed. The
     * reconstruction ring advances once per call, so skipping scheduler
     * deadlines would stretch contribution lifetimes. Aggregate due outputs
     * and post one combined scroll event instead of a burst of events.
     */
    do {
        struct tpsc_vec tick_output;
        uint64_t time_us = now_us();

        status = tpsc_engine_tick(app->engine, time_us, &tick_output);
        if (status != TPSC_OK) {
            fprintf(stderr, "trackpoint: core tick failed: %d\\n", status);
            app->tick_timing.interval_chain_active = false;
            return;
        }

        output.x += tick_output.x;
        output.y += tick_output.y;
        logical_ticks++;
        next_deadline_us += interval_us;
    } while (next_deadline_us <= now_us() &&
             app->middle_down && tpsc_engine_needs_ticks(app->engine));

    if (output.x != 0.0 || output.y != 0.0) {
        double horizontal = app->x_sign * output.x * app->scroll_scale;
        double vertical = app->y_sign * output.y * app->scroll_scale;

        post_scroll(app, vertical, horizontal);
        if (app->verbose)
            fprintf(stderr, "trackpoint: scroll x=%g y=%g\\n",
                    horizontal, vertical);
    }

    rearm = app->middle_down && tpsc_engine_needs_ticks(app->engine);
    if (rearm) {
        /* First unprocessed logical deadline; never silently discard slots. */
        app->next_tick_deadline_us = next_deadline_us;
        if (schedule_tick_deadline(app) != 0) {
            fprintf(stderr, "trackpoint: cannot rearm scroll tick timer\\n");
            rearm = false;
        }
    }

    finished_us = now_us();
    if (app->tick_timing.enabled) {
        app->tick_timing.logical_ticks += logical_ticks;
        if (logical_ticks > 1)
            app->tick_timing.catchup_callbacks++;
        if (logical_ticks > app->tick_timing.max_catchup_ticks)
            app->tick_timing.max_catchup_ticks = logical_ticks;
        tick_timing_record(app, callback_started_us, finished_us, deadline_us);
    }
    if (!rearm)
        app->tick_timing.interval_chain_active = false;
}

static bool
is_mouse_motion_event(CGEventType type)
{
    return type == kCGEventMouseMoved ||
           type == kCGEventLeftMouseDragged ||
           type == kCGEventRightMouseDragged ||
           type == kCGEventOtherMouseDragged;
}

static CGEventRef
event_tap_callback(CGEventTapProxy proxy, CGEventType type,
                   CGEventRef event, void *context)
{
    struct app *app = context;
    int64_t button;

    (void)proxy;

    if (type == kCGEventTapDisabledByTimeout ||
        type == kCGEventTapDisabledByUserInput) {
        if (app->event_tap)
            CGEventTapEnable(app->event_tap, true);
        return event;
    }

    if (type == kCGEventScrollWheel && app->edge_pressure_helper &&
        app->middle_down) {
        struct tpsc_scroll_rewrite target;

        if (scroll_rewrite_pop(app, &target)) {
            int32_t target_point_v =
                take_point_delta(target.vertical, &app->point_remainder_y);
            int32_t target_point_h =
                take_point_delta(target.horizontal, &app->point_remainder_x);

            CGEventSetIntegerValueField(
                event, kCGScrollWheelEventDeltaAxis1, target_point_v);
            CGEventSetIntegerValueField(
                event, kCGScrollWheelEventDeltaAxis2, target_point_h);
            CGEventSetIntegerValueField(
                event, kCGScrollWheelEventPointDeltaAxis1, target_point_v);
            CGEventSetIntegerValueField(
                event, kCGScrollWheelEventPointDeltaAxis2, target_point_h);
            CGEventSetDoubleValueField(
                event, kCGScrollWheelEventFixedPtDeltaAxis1,
                target.vertical);
            CGEventSetDoubleValueField(
                event, kCGScrollWheelEventFixedPtDeltaAxis2,
                target.horizontal);
            CGEventSetIntegerValueField(
                event, kCGScrollWheelEventIsContinuous, 1);
        }
        return event;
    }

    if (!app->target_present || app->seize)
        return event;

    if (type == kCGEventOtherMouseDown || type == kCGEventOtherMouseUp) {
        button = CGEventGetIntegerValueField(event, kCGMouseEventButtonNumber);
        if (button == kCGMouseButtonCenter && app->suppress_middle_click)
            return NULL;
    }

    if (app->middle_down && is_mouse_motion_event(type)) {
        CGEventSetIntegerValueField(event, kCGMouseEventDeltaX, 0);
        CGEventSetIntegerValueField(event, kCGMouseEventDeltaY, 0);
        if (app->have_scroll_anchor)
            CGEventSetLocation(event, app->scroll_anchor);
        return event;
    }

    return event;
}

static CFMachPortRef
create_active_scroll_tap(struct app *app, CGEventTapLocation location)
{
    return CGEventTapCreate(location,
                            kCGHeadInsertEventTap,
                            kCGEventTapOptionDefault,
                            CGEventMaskBit(kCGEventScrollWheel),
                            event_tap_callback,
                            app);
}

static int
setup_event_tap(struct app *app)
{
    CGEventMask mask;
    CGEventTapOptions options = kCGEventTapOptionDefault;

    if (app->seize) {
        if (!app->edge_pressure_helper)
            return 0;

        app->event_tap = create_active_scroll_tap(app, kCGHIDEventTap);
        if (app->event_tap) {
            app->scroll_rewrite_tap_location = kCGHIDEventTap;
            fprintf(stderr,
                    "trackpoint: active scroll rewrite tap created at HID tap\n");
        } else {
            fprintf(stderr,
                    "trackpoint: active HID scroll tap unavailable; "
                    "trying session tap\n");
            app->event_tap =
                create_active_scroll_tap(app, kCGSessionEventTap);
            if (app->event_tap) {
                app->scroll_rewrite_tap_location = kCGSessionEventTap;
                fprintf(stderr,
                        "trackpoint: active scroll rewrite tap created at "
                        "session tap\n");
            }
        }

        if (!app->event_tap) {
            fprintf(stderr,
                    "trackpoint: cannot create active scroll rewrite tap; "
                    "grant Accessibility/PostEvent access and relaunch.\n");
            return -2;
        }
    } else {
        mask = CGEventMaskBit(kCGEventMouseMoved) |
               CGEventMaskBit(kCGEventLeftMouseDragged) |
               CGEventMaskBit(kCGEventRightMouseDragged) |
               CGEventMaskBit(kCGEventOtherMouseDragged) |
               CGEventMaskBit(kCGEventOtherMouseDown) |
               CGEventMaskBit(kCGEventOtherMouseUp);

        app->event_tap = CGEventTapCreate(kCGHIDEventTap,
                                          kCGHeadInsertEventTap,
                                          options,
                                          mask,
                                          event_tap_callback,
                                          app);
        if (!app->event_tap) {
            fprintf(stderr,
                    "trackpoint: cannot create Quartz event tap. Grant Input "
                    "Monitoring/Accessibility permission and relaunch.\n");
            return -2;
        }
    }

    app->event_tap_source = CFMachPortCreateRunLoopSource(kCFAllocatorDefault,
                                                          app->event_tap, 0);
    if (!app->event_tap_source) {
        fprintf(stderr,
                "trackpoint: cannot create event-tap run-loop source\n");
        return -1;
    }

    CFRunLoopAddSource(CFRunLoopGetMain(), app->event_tap_source,
                       kCFRunLoopCommonModes);
    CGEventTapEnable(app->event_tap, true);
    if (app->seize && app->edge_pressure_helper) {
        fprintf(stderr,
                "trackpoint: VHID scroll carrier rewrite enabled (%s tap)\n",
                app->scroll_rewrite_tap_location == kCGHIDEventTap
                    ? "HID"
                    : "session");
    }
    return 0;
}

static int
schedule_tick_deadline(struct app *app)
{
    uint64_t now = now_us();
    uint64_t delta_us;
    dispatch_time_t deadline;

    if (!app->tick_source || app->tick_scheduled)
        return app->tick_source ? 0 : -1;

    delta_us = app->next_tick_deadline_us > now
                   ? app->next_tick_deadline_us - now
                   : 0;
    deadline = dispatch_time(DISPATCH_TIME_NOW,
                             (int64_t)(delta_us * NSEC_PER_USEC));
    dispatch_source_set_timer(app->tick_source, deadline,
                              DISPATCH_TIME_FOREVER, 0);
    app->tick_scheduled = true;
    return 0;
}

static int
arm_tick_timer(struct app *app)
{
    uint64_t interval_us;

    if (app->tick_scheduled || !app->middle_down ||
        !tpsc_engine_needs_ticks(app->engine))
        return 0;

    if (!app->tick_source) {
        app->tick_source = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER,
                                                   0, 0,
                                                   dispatch_get_main_queue());
        if (!app->tick_source)
            return -1;
        dispatch_set_context(app->tick_source, app);
        dispatch_source_set_event_handler_f(app->tick_source, tick_callback);
        dispatch_resume(app->tick_source);
    }

    interval_us = (uint64_t)tpsc_engine_tick_us(app->engine);
    if (app->tick_timing.enabled && !app->tick_timing.interval_chain_active) {
        uint64_t activation_us = now_us();
        if (app->tick_timing.last_callback_us != 0 &&
            app->tick_timing.idle_gap_count < TPSC_TICK_TIMING_CAPACITY)
            app->tick_timing.idle_gaps_us[app->tick_timing.idle_gap_count++] =
                activation_us - app->tick_timing.last_callback_us;
        app->tick_timing.last_callback_us = 0;
    }

    app->tick_timing.interval_chain_active = true;
    app->next_tick_deadline_us = now_us() + interval_us;
    return schedule_tick_deadline(app);
}

static void
cancel_tick_timer(struct app *app)
{
    app->tick_timing.interval_chain_active = false;
    app->tick_scheduled = false;
    app->next_tick_deadline_us = 0;
    if (app->tick_source)
        dispatch_source_set_timer(app->tick_source, DISPATCH_TIME_FOREVER,
                                  DISPATCH_TIME_FOREVER, 0);
}

static int
setup_hid(struct app *app)
{
    CFMutableDictionaryRef match;
    IOReturn status;
    IOOptionBits options = app->seize ? kIOHIDOptionsTypeSeizeDevice
                                      : kIOHIDOptionsTypeNone;

    app->hid_manager = IOHIDManagerCreate(kCFAllocatorDefault,
                                           kIOHIDOptionsTypeNone);
    if (!app->hid_manager)
        return -1;

    match = matching_dictionary(app);
    if (!match)
        return -1;

    IOHIDManagerSetDeviceMatching(app->hid_manager, match);
    CFRelease(match);

    IOHIDManagerRegisterDeviceMatchingCallback(app->hid_manager,
                                                device_matched, app);
    IOHIDManagerRegisterDeviceRemovalCallback(app->hid_manager,
                                               device_removed, app);
    IOHIDManagerRegisterInputValueCallback(app->hid_manager,
                                            input_value, app);
    IOHIDManagerScheduleWithRunLoop(app->hid_manager,
                                    CFRunLoopGetMain(),
                                    kCFRunLoopCommonModes);

    status = IOHIDManagerOpen(app->hid_manager, options);
    if (status != kIOReturnSuccess) {
        fprintf(stderr, "trackpoint: IOHIDManagerOpen failed: 0x%08x%s\n",
                status,
                app->seize ? " [exclusive HID open]" : "");
        if (app->seize &&
            IOHIDCheckAccess(kIOHIDRequestTypeListenEvent) !=
                kIOHIDAccessTypeGranted) {
            fprintf(stderr,
                    "trackpoint: diagnosis: Input Monitoring is not granted; "
                    "exclusive HID open cannot proceed.\n");
        } else if (app->seize) {
            fprintf(stderr,
                    "trackpoint: diagnosis: Input Monitoring reports granted, "
                    "but exclusive HID open was still denied.\n");
        }
        return -2;
    }

    return 0;
}

static const char *
profile_name(enum tpsc_profile_kind kind)
{
    switch (kind) {
    case TPSC_PROFILE_AFFINE:
        return "affine";
    case TPSC_PROFILE_QUADRATIC:
        return "quadratic";
    case TPSC_PROFILE_HYPERBOLIC:
        return "hyperbolic";
    }
    return "unknown";
}

static int
setup_core(struct app *app, const struct macos_trackpoint_config *config)
{
    struct tpsc_engine_config cfg;
    int status;

    switch (config->profile) {
    case TPSC_PROFILE_AFFINE:
        tpsc_profile_defaults_affine(&app->profile);
        app->profile.params.affine.k = config->affine_k;
        app->profile.params.affine.b = config->affine_b;
        break;
    case TPSC_PROFILE_QUADRATIC:
        tpsc_profile_defaults_quadratic(&app->profile);
        app->profile.params.quadratic.a = config->quadratic_a;
        app->profile.params.quadratic.h = config->quadratic_h;
        app->profile.params.quadratic.k = config->quadratic_k;
        break;
    case TPSC_PROFILE_HYPERBOLIC:
        tpsc_profile_defaults_hyperbolic(&app->profile);
        app->profile.params.hyperbolic.a = config->hyperbolic_a;
        app->profile.params.hyperbolic.u = config->hyperbolic_u;
        app->profile.params.hyperbolic.k = config->hyperbolic_k;
        break;
    default:
        fprintf(stderr, "trackpoint: unsupported scroll profile\n");
        return -1;
    }
    app->profile.clamp_negative_output = config->clamp_negative_output;

    tpsc_engine_config_defaults(&cfg);
    cfg.first_step_distance = config->first_step_distance;
    cfg.first_step_axis_merge_ms = config->first_step_axis_merge_ms;
    cfg.first_step_max_reports = config->first_step_max_reports;
    cfg.idle_reset_ms = config->idle_reset_ms;
    cfg.transform.apply = tpsc_profile_transform;
    cfg.transform.userdata = &app->profile;

    app->engine = tpsc_engine_create(&cfg, &status);
    if (!app->engine) {
        fprintf(stderr, "trackpoint: cannot create core engine: %d\n", status);
        return -1;
    }
    return 0;
}

static void
cleanup(struct app *app)
{
    if (app->hid_manager) {
        IOHIDManagerUnscheduleFromRunLoop(app->hid_manager,
                                          CFRunLoopGetMain(),
                                          kCFRunLoopCommonModes);
        IOHIDManagerClose(app->hid_manager, kIOHIDOptionsTypeNone);
        CFRelease(app->hid_manager);
    }
    cancel_tick_timer(app);
    if (app->tick_source) {
        dispatch_source_cancel(app->tick_source);
#if !OS_OBJECT_USE_OBJC
        dispatch_release(app->tick_source);
#endif
        app->tick_source = NULL;
    }
    if (app->event_tap_source) {
        CFRunLoopRemoveSource(CFRunLoopGetMain(), app->event_tap_source,
                              kCFRunLoopCommonModes);
        CFRelease(app->event_tap_source);
    }
    if (app->event_tap) {
        /*
         * A CGEventTap is a CFMachPort. Explicitly invalidate it before the
         * final release so WindowServer drops the registration immediately
         * even if teardown happens while this process remains alive.
         */
        CFMachPortInvalidate(app->event_tap);
        CFRelease(app->event_tap);
        app->event_tap = NULL;
    }
    if (app->edge_pressure_helper)
        (void)tpsc_edge_pressure_post_state(0, 0, 0);
    tpsc_pointer_rebound_set_enabled(false);
    tpsc_engine_destroy(app->engine);
}

int
main(int argc, char **argv)
{
    struct app app = {
        .vendor_id = DEFAULT_VENDOR_ID,
        .product_id = DEFAULT_PRODUCT_ID,
        .scroll_scale = 8.0,
        .x_sign = -1.0,
        .y_sign = -1.0,
        .suppress_middle_click = true,
    };
    struct macos_trackpoint_config config;
    char config_path[1024];
    const char *selected_config;
    struct privacy_access privacy;
    int setup_status;

    /*
     * This one-shot command runs from the installed, signed executable.
     * It must not touch HID, the event tap, or the root helper. TCC dialogs
     * are asynchronous; a future ordinary LaunchAgent start verifies them.
     */
    if (argc == 2 && strcmp(argv[1], "--request-permissions") == 0) {
        (void)check_privacy_access(true);
        fprintf(stderr,
                "trackpoint: permission registration attempted once. "
                "Approve any macOS prompts and/or enable the installed app "
                "in System Settings, then restart the LaunchAgent.\n");
        return 0;
    }

    (void)mach_timebase_info(&g_timebase);

    macos_trackpoint_config_defaults(&config);
    selected_config = config_path_from_args(argc, argv,
                                             config_path, sizeof(config_path));
    if (selected_config &&
        macos_trackpoint_config_load(&config, selected_config, false) != 0)
        return 2;

    app.scroll_scale = config.scroll_scale;
    app.suppress_middle_click = config.suppress_middle_click;
    app.system_natural_scroll = system_natural_scroll_enabled();
    if (config.natural_scroll) {
        app.x_sign *= -1.0;
        app.y_sign *= -1.0;
    }

    if (parse_args(&app, argc, argv) != 0) {
        usage(argv[0]);
        return 2;
    }

    if (app.edge_pressure_helper && !app.seize) {
        fprintf(stderr,
                "trackpoint: --edge-pressure-helper requires --seize\n");
        return 2;
    }

    privacy = check_privacy_access(false);
    tpsc_edge_pressure_client_set_enabled(app.edge_pressure_helper);
    if (tpsc_pointer_rebound_set_enabled(config.rebound_filter) != 0)
        return 1;

    if (setup_core(&app, &config) != 0) {
        cleanup(&app);
        return 1;
    }
    setup_status = setup_event_tap(&app);
    if (setup_status != 0) {
        cleanup(&app);
        if (setup_status == -2 && (!privacy.cg_post || !privacy.ax_trusted)) {
            fprintf(stderr,
                    "trackpoint: event tap blocked while TCC permission is "
                    "missing; exiting successfully so launchd does not "
                    "retry until authorization is repaired.\n");
            return 0;
        }
        return 1;
    }
    setup_status = setup_hid(&app);
    if (setup_status != 0) {
        cleanup(&app);
        if (setup_status == -2 &&
            privacy.listen != kIOHIDAccessTypeGranted) {
            fprintf(stderr,
                    "trackpoint: HID open blocked while Input Monitoring is "
                    "missing; exiting successfully so launchd does not "
                    "retry until authorization is repaired.\n");
            return 0;
        }
        return 1;
    }

    if (app.verbose) {
        fprintf(stderr,
                "trackpoint: system natural-scroll=%s\n",
                app.system_natural_scroll ? "enabled" : "disabled");
        fprintf(stderr,
                "trackpoint: scroll profile=%s clamp_negative_output=%s "
                "first_step_distance=%g first_step_axis_merge_ms=%g "
                "first_step_max_reports=%d idle_reset_ms=%g\n",
                profile_name(app.profile.kind),
                app.profile.clamp_negative_output ? "true" : "false",
                config.first_step_distance,
                config.first_step_axis_merge_ms,
                config.first_step_max_reports,
                config.idle_reset_ms);
    }
    fprintf(stderr,
            "trackpoint: running for vid=%04x pid=%04x, scale=%g, "
            "direction=%s, profile=%s%s\n",
            app.vendor_id, app.product_id, app.scroll_scale,
            config.natural_scroll ? "natural" : "traditional",
            profile_name(app.profile.kind),
            app.seize ? (app.edge_pressure_helper
                             ? " [exclusive seize + full virtual-HID pointer]"
                             : " [exclusive seize mode]")
                      : "");
    CFRunLoopRun();
    cleanup(&app);
    return 0;
}
