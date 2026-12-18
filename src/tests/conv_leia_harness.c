// Copyright 2026, Leia Inc.
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Headless harness for the POSIX Leia conversion provider: loads the
 *         provider .so through its one export (dlopen + xrtConversionPluginNegotiate,
 *         as the runtime's loader does), drives probe -> describe -> warm ->
 *         stream -> convert on host memory, and writes the views as a PNG.
 *
 *   conv_leia_harness --provider <DisplayXR-LeiaConversion.so>
 *                     [--neurd-path <libNeurD.so | dir>] [--enable 0|1]
 *                     [--set KEY=VALUE]... [--expect absent|disabled|ready|refused]
 *                     [--input <image>] [--out <views.png>] [--frames N]
 *                     [--convergence <rel 0..1 | -1 = auto>] [--strength S]
 *                     [--eye-x X[,X...]] [--eye-y Y] [--eye-z Z] [--rect WxH | --no-rect]
 *                     [--depth <depth.f32>] [--list-settings]
 *
 * Viewpoints are passed the way the runtime passes them (ADR-048): two eyes
 * 64 mm apart around a midpoint (--eye-x, metres; a comma list sweeps it, --frames
 * per value, views written as <out>.<i>.png), rect-relative (--rect, metres; the
 * default is a 15.6-inch 16:9 panel) or panel-relative without a rect (--no-rect).
 * --depth requests the aux depth of the same inference and writes the last one
 * as raw little-endian float32 (the target's extent is printed).
 *
 * --list-settings prints what the provider declares through describe_settings
 * (key, type, default, help), checks each row is well-formed and exits; no
 * probe, like `displayxr-cli conv options`.
 *
 * Settings reach the provider ONLY through the fake host's get_setting, as in
 * the runtime. --expect absent / disabled check the gate without NeurD and exit
 * (ctest). With --input, prints one line per frame plus a summary (warm ms,
 * first / median / p90 / mean convert ms).
 */

#include "xrt/xrt_conversion_plugin.h"

#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image.h"
#include "stb_image_write.h"

#include <dlfcn.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#include <IOSurface/IOSurface.h>

/*!
 * --iosurface: the conversion host's macOS GPU lane, in process. Images are
 * GLOBAL IOSurfaces with a pixel format, as the runtime's glue and the host
 * create them (xrt_conv_image::handle = the IOSurfaceRef).
 */
static IOSurfaceRef
harness_surface(uint32_t w, uint32_t h, uint32_t fmt)
{
	int32_t fourcc = fmt == XRT_CONV_FMT_R32_FLOAT ? 'L00f'
	                 : (fmt == XRT_CONV_FMT_BGRA8_UNORM || fmt == XRT_CONV_FMT_BGRA8_SRGB) ? 'BGRA'
	                                                                                        : 'RGBA';
	int32_t iw = (int32_t)w, ih = (int32_t)h, bpe = 4;
	CFStringRef keys[5] = {CFSTR("IOSurfaceWidth"), CFSTR("IOSurfaceHeight"), CFSTR("IOSurfaceBytesPerElement"),
	                       CFSTR("IOSurfacePixelFormat"), CFSTR("IOSurfaceIsGlobal")};
	CFNumberRef n[4] = {CFNumberCreate(NULL, kCFNumberSInt32Type, &iw), CFNumberCreate(NULL, kCFNumberSInt32Type, &ih),
	                    CFNumberCreate(NULL, kCFNumberSInt32Type, &bpe),
	                    CFNumberCreate(NULL, kCFNumberSInt32Type, &fourcc)};
	CFTypeRef v[5] = {n[0], n[1], n[2], n[3], kCFBooleanTrue};
	CFDictionaryRef d = CFDictionaryCreate(NULL, (const void **)keys, (const void **)v, 5,
	                                       &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	for (int i = 0; i < 4; i++) {
		CFRelease(n[i]);
	}
	IOSurfaceRef s = IOSurfaceCreate(d);
	CFRelease(d);
	return s;
}

//! Copy rows of @p row_bytes between host memory and @p s (to_surface: into it).
static void
harness_surface_copy(IOSurfaceRef s, void *host, uint32_t host_stride, uint32_t row_bytes, uint32_t rows, bool to_surface)
{
	IOSurfaceLock(s, to_surface ? 0 : kIOSurfaceLockReadOnly, NULL);
	uint8_t *base = (uint8_t *)IOSurfaceGetBaseAddress(s);
	const size_t pitch = IOSurfaceGetBytesPerRow(s);
	for (uint32_t y = 0; y < rows; y++) {
		if (to_surface) {
			memcpy(base + y * pitch, (uint8_t *)host + (size_t)y * host_stride, row_bytes);
		} else {
			memcpy((uint8_t *)host + (size_t)y * host_stride, base + y * pitch, row_bytes);
		}
	}
	IOSurfaceUnlock(s, to_surface ? 0 : kIOSurfaceLockReadOnly, NULL);
}
#endif

#define MAX_SETTINGS 32

static const char *g_keys[MAX_SETTINGS];
static const char *g_vals[MAX_SETTINGS];
static int g_nsettings = 0;
static int g_notifies = 0;

static void
add_setting(const char *k, const char *v)
{
	if (g_nsettings < MAX_SETTINGS) {
		g_keys[g_nsettings] = k;
		g_vals[g_nsettings] = v;
		g_nsettings++;
	}
}

/*
 * User-facing strings (the provider's name, a capability's name and backend,
 * the status hint, a state's detail line, a setting's help) do not name the
 * conversion technology. Setting keys, file names and log lines may.
 */
static bool
names_technology(const char *s)
{
	static const char k_word[] = "neurd";
	for (; s != NULL && *s != '\0'; s++) {
		if (strncasecmp(s, k_word, sizeof(k_word) - 1) == 0) {
			return true;
		}
	}
	return false;
}

static bool
plain(const char *what, const char *s)
{
	if (names_technology(s)) {
		fprintf(stderr, "FAIL wording: %s names the conversion technology: \"%s\"\n", what, s);
		return false;
	}
	return true;
}

static bool
fake_get_setting(const char *key, char *buf, uint32_t size)
{
	for (int i = g_nsettings - 1; i >= 0; i--) {
		if (strcasecmp(g_keys[i], key) == 0 && size > 0) {
			snprintf(buf, size, "%s", g_vals[i]);
			return true;
		}
	}
	return false;
}

static void
fake_notify(uint32_t cap_id)
{
	(void)cap_id;
	g_notifies++;
}

static bool
never(void *ctx)
{
	(void)ctx;
	return false;
}

static double
now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec / 1e6;
}

static int
cmp_double(const void *a, const void *b)
{
	const double x = *(const double *)a, y = *(const double *)b;
	return x < y ? -1 : (x > y ? 1 : 0);
}

static const char *
state_str(uint32_t s)
{
	static const char *const n[] = {"UNKNOWN", "READY",    "WARMING",   "ABSENT",      "INCOMPATIBLE", "UNLICENSED",
	                                "FAILED",  "DISABLED", "INSTALLED", "DOWNLOADING", "EVICTED"};
	return s < sizeof(n) / sizeof(n[0]) ? n[s] : "?";
}

int
main(int argc, char **argv)
{
	const char *provider = NULL, *expect = NULL, *input = NULL, *out_png = "views.png";
	int frames = 10;
	float convergence = -1.0f, strength = 1.0f;
	float eye_xs[16] = {0.0f};
	int n_eye_x = 1;
	float eye_y = 0.0f, eye_z = 0.6f, rect_w = 0.344f, rect_h = 0.194f;
	bool use_rect = true;
	bool use_iosurface = false; //!< --iosurface (macOS): the IOSurface GPU lane
	const char *depth_out = NULL;
	bool list_settings = false;
	for (int i = 1; i < argc; i++) {
		const char *a = argv[i];
		const char *v = i + 1 < argc ? argv[i + 1] : NULL;
		if (strcmp(a, "--provider") == 0 && v) {
			provider = v, i++;
		} else if (strcmp(a, "--neurd-path") == 0 && v) {
			add_setting("NeurDPath", v), i++;
		} else if (strcmp(a, "--enable") == 0 && v) {
			add_setting("Enable", v), i++;
		} else if (strcmp(a, "--set") == 0 && v) {
			char *kv = strdup(v);
			char *eq = strchr(kv, '=');
			if (eq == NULL) {
				fprintf(stderr, "--set wants KEY=VALUE\n");
				return 2;
			}
			*eq = '\0';
			add_setting(kv, eq + 1), i++;
		} else if (strcmp(a, "--expect") == 0 && v) {
			expect = v, i++;
		} else if (strcmp(a, "--input") == 0 && v) {
			input = v, i++;
		} else if (strcmp(a, "--out") == 0 && v) {
			out_png = v, i++;
		} else if (strcmp(a, "--frames") == 0 && v) {
			frames = atoi(v), i++;
		} else if (strcmp(a, "--convergence") == 0 && v) {
			convergence = strtof(v, NULL), i++;
		} else if (strcmp(a, "--strength") == 0 && v) {
			strength = strtof(v, NULL), i++;
		} else if (strcmp(a, "--eye-x") == 0 && v) {
			n_eye_x = 0;
			for (const char *p = v; *p != '\0' && n_eye_x < 16;) {
				char *end = NULL;
				eye_xs[n_eye_x++] = strtof(p, &end);
				p = (*end == ',') ? end + 1 : end;
			}
			i++;
		} else if (strcmp(a, "--eye-y") == 0 && v) {
			eye_y = strtof(v, NULL), i++;
		} else if (strcmp(a, "--eye-z") == 0 && v) {
			eye_z = strtof(v, NULL), i++;
		} else if (strcmp(a, "--rect") == 0 && v) {
			if (sscanf(v, "%fx%f", &rect_w, &rect_h) != 2) {
				fprintf(stderr, "--rect wants WxH in metres\n");
				return 2;
			}
			i++;
		} else if (strcmp(a, "--no-rect") == 0) {
			use_rect = false;
		} else if (strcmp(a, "--iosurface") == 0) {
#ifdef __APPLE__
			use_iosurface = true;
#else
			fprintf(stderr, "--iosurface: macOS only\n");
			return 2;
#endif
		} else if (strcmp(a, "--list-settings") == 0) {
			list_settings = true;
		} else if (strcmp(a, "--depth") == 0 && v) {
			depth_out = v, i++;
		} else {
			fprintf(stderr, "unknown argument %s\n", a);
			return 2;
		}
	}
	if (provider == NULL) {
		fprintf(stderr, "--provider is required\n");
		return 2;
	}

	void *so = dlopen(provider, RTLD_NOW | RTLD_LOCAL);
	if (so == NULL) {
		fprintf(stderr, "dlopen(%s): %s\n", provider, dlerror());
		return 1;
	}
	xrt_conversion_plugin_negotiate_fn_t neg =
	    (xrt_conversion_plugin_negotiate_fn_t)dlsym(so, XRT_CONVERSION_PLUGIN_ENTRYPOINT_NAME);
	if (neg == NULL) {
		fprintf(stderr, "no %s export\n", XRT_CONVERSION_PLUGIN_ENTRYPOINT_NAME);
		return 1;
	}
	struct xrt_conversion_plugin_host_iface host;
	memset(&host, 0, sizeof(host));
	host.struct_size = (uint32_t)sizeof(host);
	host.host_api_version = XRT_CONVERSION_PLUGIN_API_VERSION_CURRENT;
	host.host_flags = 2u; // headless
	host.get_setting = fake_get_setting;
	host.notify_changed = fake_notify;
	struct xrt_conversion_plugin_iface *iface = NULL;
	uint32_t pv = 0;
	if (neg(XRT_CONVERSION_PLUGIN_API_VERSION_CURRENT, &host, &iface, &pv) != XRT_SUCCESS || iface == NULL) {
		fprintf(stderr, "negotiate failed (provider api %u)\n", pv);
		return 1;
	}
	printf("provider: id=%s name=\"%s\" vendor=\"%s\" version=%s api=%u\n", iface->id, iface->display_name,
	       iface->vendor, iface->version, pv);
	if (strcmp(iface->display_name, "DXR Leia Conversion") != 0) {
		fprintf(stderr, "FAIL wording: the provider's name is \"%s\", expected \"Leia conversion\"\n",
		        iface->display_name);
		return 1;
	}

	if (list_settings) {
#ifdef XRT_CONVERSION_PLUGIN_HAS_DESCRIBE_SETTINGS
		if (!XRT_CONV_IFACE_HAS(iface, describe_settings)) {
			fprintf(stderr, "the provider declares no settings (no describe_settings slot)\n");
			return 1;
		}
		const struct xrt_component_setting_desc *d = NULL;
		const uint32_t n = iface->describe_settings(&d);
		bool ok = n > 0 && d != NULL && iface->describe_settings(NULL) == n;
		for (uint32_t i = 0; ok && i < n; i++) {
			if (d[i].key == NULL || d[i].key[0] == '\0' || d[i].type == NULL || d[i].default_value == NULL ||
			    d[i].help == NULL) {
				fprintf(stderr, "setting %u is malformed\n", i);
				ok = false;
				break;
			}
			for (uint32_t j = 0; j < i; j++) {
				if (strcasecmp(d[i].key, d[j].key) == 0) {
					fprintf(stderr, "setting %s is declared twice\n", d[i].key);
					ok = false;
				}
			}
			printf("  %-18s %-7s default=%-8s %s\n", d[i].key, d[i].type,
			       d[i].default_value[0] ? d[i].default_value : "-", d[i].help);
			if (!plain("a setting's help", d[i].help)) {
				ok = false;
			}
		}
		if (ok) {
			printf("settings: %u declared\n", n);
		}
		return ok ? 0 : 1;
#else
		fprintf(stderr, "built against runtime headers without describe_settings\n");
		return 1;
#endif
	}

	struct xrt_conv_provider_status ps;
	memset(&ps, 0, sizeof(ps));
	ps.struct_size = (uint32_t)sizeof(ps);
	iface->get_provider_status(&ps);
	printf("provider status: %u (%s)\n", ps.state, ps.hint);
	if (!plain("the status hint", ps.hint)) {
		return 1;
	}

	struct xrt_conversion_plugin_instance *inst = NULL;
	if (iface->probe(&inst) != XRT_SUCCESS || inst == NULL) {
		fprintf(stderr, "probe failed\n");
		return 1;
	}
	uint32_t count = 0;
	iface->describe_cap(inst, 0, NULL, &count);
	uint32_t views_cap = 0;
	for (uint32_t i = 0; i < count; i++) {
		struct xrt_conv_capability c;
		memset(&c, 0, sizeof(c));
		c.struct_size = (uint32_t)sizeof(c);
		iface->describe_cap(inst, i, &c, NULL);
		printf("cap %u: id=%u task=%u \"%s\" outputs=0x%x mem=0x%x sync=0x%x flags=0x%x licence=%u backend=%s "
		       "model=%s %s views=%u..%u est=%ums\n",
		       i, c.cap_id, c.task, c.display_name, c.outputs, c.import_memory_kinds, c.import_sync_kinds, c.flags,
		       c.licence_class, c.backend, c.model_id, c.model_version, c.min_views, c.max_views,
		       c.est_latency_ms);
		if (!plain("a capability's name", c.display_name) || !plain("a capability's backend", c.backend)) {
			return 1;
		}
		if (c.task == XRT_CONV_TASK_VIEWS_MONO) {
			views_cap = c.cap_id;
		}
	}
	struct xrt_conv_state st;
	memset(&st, 0, sizeof(st));
	st.struct_size = (uint32_t)sizeof(st);
	if (views_cap == 0) {
		fprintf(stderr, "no VIEWS_MONO capability\n");
		return 1;
	}
	iface->get_state(inst, views_cap, &st);
	printf("state before warm: %s (reason %u, retryable %u) version=\"%s\" detail=\"%s\"\n", state_str(st.state),
	       st.failure_reason, st.retryable, st.version, st.detail);
	if (!plain("the state's detail line", st.detail)) {
		return 1;
	}

	if (expect != NULL && strcmp(expect, "absent") == 0) {
		const bool ok = st.state == XRT_CONV_STATE_ABSENT && st.failure_reason == XRT_CONV_FAIL_MODEL &&
		                ps.state == 2u && iface->warm(inst, views_cap, never, NULL) != XRT_SUCCESS;
		iface->get_state(inst, views_cap, &st);
		printf("after warm: %s\n", state_str(st.state));
		iface->destroy(inst);
		printf("%s\n", ok && st.state == XRT_CONV_STATE_ABSENT ? "PASS absent" : "FAIL absent");
		return ok && st.state == XRT_CONV_STATE_ABSENT ? 0 : 1;
	}
	if (expect != NULL && strcmp(expect, "disabled") == 0) {
		const bool ok = st.state == XRT_CONV_STATE_DISABLED && iface->warm(inst, views_cap, never, NULL) != XRT_SUCCESS;
		iface->destroy(inst);
		printf("%s\n", ok ? "PASS disabled" : "FAIL disabled");
		return ok ? 0 : 1;
	}

	const double tw0 = now_ms();
	const xrt_result_t wr = iface->warm(inst, views_cap, never, NULL);
	const double warm_ms = now_ms() - tw0;
	iface->get_state(inst, views_cap, &st);
	printf("warm: %s in %.0f ms -> %s (reason %u) version=\"%s\" detail=\"%s\"\n", wr == XRT_SUCCESS ? "OK" : "FAILED",
	       warm_ms, state_str(st.state), st.failure_reason, st.version, st.detail);
	for (uint32_t i = 0; i < count; i++) {
		struct xrt_conv_capability c;
		memset(&c, 0, sizeof(c));
		c.struct_size = (uint32_t)sizeof(c);
		iface->describe_cap(inst, i, &c, NULL);
		printf("cap %u after warm: flags=0x%x licence=%u commercial_ok=%u backend=%s version=%s outputs=0x%x\n", i,
		       c.flags, c.licence_class, c.commercial_ok, c.backend, c.model_version, c.outputs);
	}
	if (expect != NULL && strcmp(expect, "refused") == 0) {
		// The library failed its signature check under enforcement: not loaded,
		// FAILED(LOAD), retryable (a reinstall can fix it), and the detail says why.
		const bool ok = wr != XRT_SUCCESS && st.state == XRT_CONV_STATE_FAILED &&
		                st.failure_reason == XRT_CONV_FAIL_LOAD && st.retryable &&
		                strstr(st.detail, "signature") != NULL;
		iface->destroy(inst);
		printf("%s\n", ok ? "PASS refused" : "FAIL refused");
		return ok ? 0 : 1;
	}
	if (wr != XRT_SUCCESS) {
		iface->destroy(inst);
		return expect != NULL && strcmp(expect, "ready") != 0 ? 0 : 1;
	}
	if (input == NULL) {
		iface->destroy(inst);
		return 0;
	}

	int w = 0, h = 0, n = 0;
	uint8_t *rgba = stbi_load(input, &w, &h, &n, 4);
	if (rgba == NULL) {
		fprintf(stderr, "cannot read %s\n", input);
		return 1;
	}
	struct xrt_conv_stream_info si;
	memset(&si, 0, sizeof(si));
	si.struct_size = (uint32_t)sizeof(si);
	si.input_kind = XRT_CONV_INPUT_MONO;
	si.outputs = XRT_CONV_OUT_VIEWS | (depth_out != NULL ? XRT_CONV_OUT_DEPTH : 0u);
	si.content_hint = XRT_CONV_CONTENT_VIDEO;
	si.view_count = 2;
	si.views_layout = XRT_CONV_VIEWS_ROW;
	si.max_input_width = (uint32_t)w;
	si.max_input_height = (uint32_t)h;
	uint64_t stream = 0;
	if (iface->stream_create(inst, views_cap, &si, &stream) != XRT_SUCCESS) {
		fprintf(stderr, "stream_create failed\n");
		return 1;
	}
	struct xrt_conv_output_desc od;
	memset(&od, 0, sizeof(od));
	od.struct_size = (uint32_t)sizeof(od);
	iface->stream_get_output_desc(inst, stream, (uint32_t)w, (uint32_t)h, &od);
	printf("input %dx%d -> views target %ux%u fmt %u (depth %ux%u)\n", w, h, od.views_width, od.views_height,
	       od.views_format, od.depth_width, od.depth_height);
	const uint32_t vstride = od.views_width * 4u;
	uint8_t *views = calloc((size_t)vstride * od.views_height, 1);
	float *depth = depth_out != NULL && od.depth_width > 0 ? calloc((size_t)od.depth_width * od.depth_height, 4) : NULL;

	struct xrt_conv_frame_in fin;
	memset(&fin, 0, sizeof(fin));
	fin.struct_size = (uint32_t)sizeof(fin);
	fin.image_count = 1;
	fin.image_role[0] = XRT_CONV_IMG_COLOR;
	struct xrt_conv_image *im = &fin.images[0];
	im->memory_kind = XRT_CONV_MEM_CPU;
	im->import_key = 1;
	im->cpu_ptr = rgba;
	im->byte_size = (uint64_t)w * h * 4u;
	im->width = (uint32_t)w;
	im->height = (uint32_t)h;
	im->format = XRT_CONV_FMT_RGBA8_UNORM;
	im->row_stride = (uint32_t)w * 4u;
	im->sync.kind = XRT_CONV_SYNC_NONE;
#ifdef __APPLE__
	IOSurfaceRef s_in = NULL, s_views = NULL, s_depth = NULL;
	if (use_iosurface) {
		s_in = harness_surface((uint32_t)w, (uint32_t)h, XRT_CONV_FMT_RGBA8_UNORM);
		s_views = harness_surface(od.views_width, od.views_height, od.views_format);
		s_depth = depth != NULL ? harness_surface(od.depth_width, od.depth_height, XRT_CONV_FMT_R32_FLOAT) : NULL;
		if (s_in == NULL || s_views == NULL || (depth != NULL && s_depth == NULL)) {
			fprintf(stderr, "--iosurface: IOSurfaceCreate failed\n");
			return 1;
		}
		harness_surface_copy(s_in, rgba, (uint32_t)w * 4u, (uint32_t)w * 4u, (uint32_t)h, true);
		im->memory_kind = XRT_CONV_MEM_IOSURFACE;
		im->handle = (uint64_t)(uintptr_t)s_in;
		im->cpu_ptr = NULL;
		im->row_stride = 0;
		printf("transport: IOSurface (input %u, views %u, depth %u)\n", IOSurfaceGetID(s_in), IOSurfaceGetID(s_views),
		       s_depth != NULL ? IOSurfaceGetID(s_depth) : 0u);
	}
#endif

	const int frames_per_eye = frames;
	frames = frames_per_eye * n_eye_x;
	double *ms = calloc((size_t)(frames > 0 ? frames : 1), sizeof(double));
	int ok_frames = 0;
	for (int f = 0; f < frames; f++) {
		const int ei = f / (frames_per_eye > 0 ? frames_per_eye : 1);
		const float ex = eye_xs[ei];
		struct xrt_conv_params pa;
		memset(&pa, 0, sizeof(pa));
		pa.struct_size = (uint32_t)sizeof(pa);
		pa.frame_id = (uint64_t)f + 1u;
		pa.strength = strength;
		pa.view_count = 2;
		pa.content_hint = XRT_CONV_CONTENT_VIDEO;
		pa.viewpoint_count = 2;
		pa.viewpoints_xyz[0][0] = ex - 0.032f;
		pa.viewpoints_xyz[0][1] = eye_y;
		pa.viewpoints_xyz[0][2] = eye_z;
		pa.viewpoints_xyz[1][0] = ex + 0.032f;
		pa.viewpoints_xyz[1][1] = eye_y;
		pa.viewpoints_xyz[1][2] = eye_z;
		pa.baseline_m = 0.064f;
		pa.nominal_z_m = 0.6f;
		pa.axis_mode = XRT_CONV_AXIS_XY;
		if (use_rect) {
			pa.viewpoint_frame = 1u; // rect-relative, as the runtime's policy passes them
			pa.rect_width_m = rect_w;
			pa.rect_height_m = rect_h;
		}
		if (convergence >= 0.0f) {
			// DECODED in the AFFINE_INVERSE units the provider maps from (1 - rel).
			pa.convergence_mode = XRT_CONV_CONVERGENCE_DECODED;
			pa.convergence = 1.0f - convergence;
		} else {
			pa.convergence_mode = XRT_CONV_CONVERGENCE_AUTO;
		}
		struct xrt_conv_frame_out fo;
		memset(&fo, 0, sizeof(fo));
		fo.struct_size = (uint32_t)sizeof(fo);
		fo.views.memory_kind = XRT_CONV_MEM_CPU;
		fo.views.import_key = 2;
		fo.views.cpu_ptr = views;
		fo.views.byte_size = (uint64_t)vstride * od.views_height;
		fo.views.width = od.views_width;
		fo.views.height = od.views_height;
		fo.views.format = od.views_format;
		fo.views.row_stride = vstride;
		fo.views.sync.kind = XRT_CONV_SYNC_NONE;
#ifdef __APPLE__
		if (use_iosurface) {
			fo.views.memory_kind = XRT_CONV_MEM_IOSURFACE;
			fo.views.handle = (uint64_t)(uintptr_t)s_views;
			fo.views.cpu_ptr = NULL;
			fo.views.row_stride = 0;
		}
#endif
		if (depth != NULL) {
			fo.depth.memory_kind = XRT_CONV_MEM_CPU;
			fo.depth.import_key = 3;
			fo.depth.cpu_ptr = depth;
			fo.depth.byte_size = (uint64_t)od.depth_width * od.depth_height * 4u;
			fo.depth.width = od.depth_width;
			fo.depth.height = od.depth_height;
			fo.depth.format = XRT_CONV_FMT_R32_FLOAT;
			fo.depth.row_stride = od.depth_width * 4u;
			fo.depth.sync.kind = XRT_CONV_SYNC_NONE;
#ifdef __APPLE__
			if (use_iosurface) {
				fo.depth.memory_kind = XRT_CONV_MEM_IOSURFACE;
				fo.depth.handle = (uint64_t)(uintptr_t)s_depth;
				fo.depth.cpu_ptr = NULL;
				fo.depth.row_stride = 0;
			}
#endif
		}
		const double t0 = now_ms();
		const xrt_result_t r = iface->stream_convert(inst, stream, &fin, &pa, &fo);
		ms[f] = now_ms() - t0;
		printf("frame %d: eye_x=%+.3f %s written=0x%x %.1f ms\n", f, (double)ex, r == XRT_SUCCESS ? "OK" : "FAILED",
		       fo.written, ms[f]);
		if (r == XRT_SUCCESS && (fo.written & XRT_CONV_OUT_DEPTH) != 0 && f == frames - 1) {
			printf("depth: %ux%u kind=%u scale=%g shift=%g near=%g far=%g conv=%g (flags 0x%x) relief=%u %g %g "
			       "same_inference=%u frame=%llu\n",
			       fo.depth.width, fo.depth.height, fo.depth_info.kind, (double)fo.depth_info.value_scale,
			       (double)fo.depth_info.value_shift, (double)fo.depth_info.near_value,
			       (double)fo.depth_info.far_value, (double)fo.depth_info.convergence_value,
			       fo.depth_info.suggest_flags, fo.depth_info.relief_valid, (double)fo.depth_info.relief_scale,
			       (double)fo.depth_info.relief_offset, fo.depth_info.same_inference,
			       (unsigned long long)fo.depth_info.provider_frame_id);
#ifdef __APPLE__
			if (use_iosurface && s_depth != NULL) {
				harness_surface_copy(s_depth, depth, od.depth_width * 4u, od.depth_width * 4u, od.depth_height, false);
			}
#endif
			FILE *df = fopen(depth_out, "wb");
			if (df != NULL) {
				fwrite(depth, 4, (size_t)od.depth_width * od.depth_height, df);
				fclose(df);
				printf("wrote %s\n", depth_out);
			}
		}
		ok_frames += r == XRT_SUCCESS && (fo.written & XRT_CONV_OUT_VIEWS) != 0;
		if (r == XRT_SUCCESS && (f + 1) % (frames_per_eye > 0 ? frames_per_eye : 1) == 0) {
			char name[1024];
			if (n_eye_x > 1) {
				snprintf(name, sizeof(name), "%s.%d.png", out_png, ei);
			} else {
				snprintf(name, sizeof(name), "%s", out_png);
			}
#ifdef __APPLE__
			if (use_iosurface) {
				harness_surface_copy(s_views, views, vstride, vstride, od.views_height, false);
			}
#endif
			stbi_write_png(name, (int)od.views_width, (int)od.views_height, 4, views, (int)vstride);
			printf("wrote %s (eye_x=%+.3f)\n", name, (double)ex);
		}
	}
	if (frames > 0) {
		const double first = ms[0];
		double sum = 0.0;
		for (int f = 1; f < frames; f++) {
			sum += ms[f];
		}
		qsort(ms + 1, (size_t)(frames - 1), sizeof(double), cmp_double);
		const int steady = frames - 1;
		printf("SUMMARY warm_ms=%.0f first_ms=%.1f steady_n=%d median_ms=%.1f p90_ms=%.1f mean_ms=%.1f ok=%d/%d\n",
		       warm_ms, first, steady, steady > 0 ? ms[1 + steady / 2] : 0.0,
		       steady > 0 ? ms[1 + (int)floor(0.9 * (steady - 1))] : 0.0, steady > 0 ? sum / steady : 0.0, ok_frames,
		       frames);
	}
	{
		struct xrt_conv_capability c;
		memset(&c, 0, sizeof(c));
		c.struct_size = (uint32_t)sizeof(c);
		for (uint32_t i = 0; i < count; i++) {
			iface->describe_cap(inst, i, &c, NULL);
			if (c.cap_id == views_cap) {
				printf("provider-measured NeurD convert (EMA): %u ms\n", c.est_latency_ms);
			}
		}
	}
	iface->stream_destroy(inst, stream);
	iface->destroy(inst);
#ifdef __APPLE__
	if (s_in != NULL) {
		CFRelease(s_in);
	}
	if (s_views != NULL) {
		CFRelease(s_views);
	}
	if (s_depth != NULL) {
		CFRelease(s_depth);
	}
#endif
	stbi_image_free(rgba);
	free(views);
	free(depth);
	free(ms);
	return ok_frames == frames ? 0 : 1;
}
