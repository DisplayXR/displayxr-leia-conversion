// Copyright 2026, Leia Inc.
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  NeurD module of the conversion provider's POSIX arm (desktop Linux,
 *         macOS): discovery, load, licence / init, streams and the CPU convert
 *         over libNeurD.so (libNeurD.dylib on macOS). Implements the
 *         leia_lift_neurd.h lifecycle the provider uses (the Windows arm's
 *         leia_lift_neurd.cpp is D3D11 throughout and is not compiled here)
 *         plus leia_conv_neurd_cpu.h.
 *
 *  - Dynamic load only. libNeurD.so is found without loading it (presence is a
 *    stat + VERSION.txt read), in this order:
 *      1. the provider's NeurDPath setting (the .so, or the directory holding it;
 *         an explicit pin: nothing else is looked at);
 *      2. the NeurD runtime package's install directory: /opt/immersity/neurd-runtime
 *         (the neurd-runtime .deb), /Library/Application Support/Immersity/NeurD-Runtime
 *         on macOS (the .pkg); NeurD's own loader falls back to it too;
 *      3. NEURD_PATH (file or directory; the variable NeurD's loader reads);
 *      4. each directory of LD_LIBRARY_PATH (DYLD_LIBRARY_PATH on macOS, where a
 *         hardened host strips it; NeurD's loader's default search);
 *      5. the per-user root: ${XDG_DATA_HOME:-~/.local/share}/LeiaInc/NeurD-Runtime,
 *         ~/Library/Application Support/Immersity/NeurD-Runtime on macOS (an
 *         unpacked runtime, for development and boxes without the package).
 *    The install's VERSION.txt (written by NeurD's own install rules next to
 *    the library) is the pre-load version, the VERSIONINFO twin of Windows.
 *
 *  - Verified before it is loaded (leia_neurd_sig.h): the resolved file is
 *    checked against the signed SIGNATURES manifest next to it and must sit in
 *    a root-only directory; then that same resolved path is dlopen'ed. The
 *    SignatureCheck setting and LEIA_NEURD_MIN_SIGNED_VERSION_LINUX decide
 *    between refusing (enforce) and one WARN then load (audit). macOS has no
 *    signed NeurD release yet: an unsigned library loads (one WARN) only from a
 *    root-only location, the .pkg's (leia_sig_decide_macos). Not
 *    dlopen("/proc/self/fd/N"): libNeurD.so finds its bundled neighbours
 *    through RUNPATH $ORIGIN, which would then point at /proc/self/fd. The
 *    root-only directory is what keeps the checked file the loaded one.
 *
 *  - One NeurD per process (NeurD's rule), loaded and initialised on the
 *    runtime's thread by warm() (manual activation; the provider never runs
 *    an activation thread). Initialised multithreaded: NeurD then runs every
 *    call on its own worker, which owns its EGL / OpenGL context (its Metal
 *    queue on macOS), so the runtime may call from any thread. Never de-initialised, never dlclose'd
 *    (NeurD spins threads).
 *
 *  - The CPU convert: packed BGR8 in, BGR8 side-by-side views out, owned by
 *    NeurD until the next convert. NeurD's Linux backends (OpenVINO; CUDA when
 *    built with TensorRT) run inference there; OpenVINO picks GPU / NPU / CPU
 *    itself (NEURD_OV_DEVICE in the hosting process's environment overrides).
 *    On macOS NeurD runs CoreML (Neural Engine / GPU; OpenVINO as its
 *    fallback) and renders the views with Metal.
 *    With NeurD_convert_stream_cpu_ex (NeurD >= 0.5.0) the views follow the
 *    viewer exactly as the Windows module's NeurD_convert_stream_dx_ex does:
 *    the same metric off-axis camera built by the same helper
 *    (leia_lift_oa_build) from the runtime's rect-relative viewpoints, the same
 *    dimensionless fallback (leia_lift_vp_map), and the float depth of the
 *    same inference (OpenVINO). Older NeurD: NeurD_convert_stream_cpu, its
 *    fixed pair scaled to the eyes' separation, no depth, no look-around.
 *
 *  - Never throws; errors return false with one WARN per site.
 *
 * @ingroup conv_leia
 */

#include "leia_conv_neurd_cpu.h"
#include "leia_lift_depth.h"
#include "leia_lift_viewpoint.h"
#include "leia_neurd_sig.h"

#include <NeurD.h>

#include "util/u_logging.h"

#include <dlfcn.h>
#include <limits.h>
#ifdef __linux__
#include <link.h> // dladdr1 / ElfW: the table-size fallback for libraries without NeurD_get_table_size
#endif
#include <stddef.h>
#include <strings.h>
#include <sys/stat.h>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <new>
#include <string>
#include <vector>

//! A NeurD function-table entry the provider may call: see neurd_table_has(). The
//! offsetof() bound is checked BEFORE the entry is read, so an entry past the end
//! of an older library's table is never dereferenced.
#define LEIA_NEURD_HAS(nd, name)                                                                                     \
	(neurd_table_has((nd), NEURD_##name##_INTRODUCED_IN, offsetof(struct NeurD, name)) && (nd)->name != nullptr)

namespace {

/*
 *
 * The loaded NeurD's function-table size (the cpu_ex hazard guard).
 *
 * NeurD_load returns a table that only ever grows at the end; an entry is
 * documented with the version that introduced it, and NeurD's own inline
 * wrappers test `version >= introduced && entry != NULL`. That test reads the
 * entry, so it is only sound when the library's table is at least as long as
 * the caller's header says. It is not for the one version where they can
 * disagree: a library built at version V BEFORE an entry tagged V was added
 * (media_sdk dev was 0.5.0 both before and after NeurD_convert_stream_cpu_ex
 * landed, and a 0.5.0 build without it exists). There the read lands past the
 * end of the library's table, and calling what it finds segfaults.
 *
 * So the provider learns the table's real size and checks the entry's offset
 * against it before reading the entry:
 *   1. NeurD_get_table_size(), when the library exports it (the explicit query);
 *   2. else (Linux) the size of the dynamic symbol the table pointer points at,
 *      through dladdr1(RTLD_DL_SYMENT): libNeurD.so builds without the export
 *      version script (before media_sdk's Linux installer, every 0.4.x) export
 *      the table object `g_NeurD` with its ELF st_size. macOS has no such
 *      query, and needs none: every macOS NeurD exports NeurD_get_table_size;
 *   3. else unknown: an entry is then trusted only when the library's version
 *      is STRICTLY newer than the entry's (a later version always carries it);
 *      an entry introduced at exactly the library's version is treated as
 *      absent -- the caller takes its fallback (convert_stream_cpu), never the
 *      guess.
 *
 */

size_t g_table_bytes = 0;            //!< 0 = unknown
const char *g_table_src = "unknown"; //!< how g_table_bytes was learned

//! NeurD exports this from the version that adds it; resolved by name, so the
//! provider needs no header for it.
typedef uint32_t (*PFN_neurd_get_table_size)(void);

size_t
neurd_table_size(void *lib, struct NeurD const *nd, const char **src)
{
	const auto fn = reinterpret_cast<PFN_neurd_get_table_size>(dlsym(lib, "NeurD_get_table_size"));
	if (fn != nullptr) {
		const uint32_t n = fn();
		if (n >= sizeof(uint64_t) && n <= 65536u) {
			*src = "NeurD_get_table_size";
			return n;
		}
	}
#ifdef __linux__
	Dl_info info = {};
	void *extra = nullptr;
	if (dladdr1(nd, &info, &extra, RTLD_DL_SYMENT) == 0) {
		extra = nullptr;
	}
	const ElfW(Sym) *sym = static_cast<const ElfW(Sym) *>(extra);
	if (sym != nullptr &&
	    info.dli_saddr == nd && ELF64_ST_TYPE(sym->st_info) == STT_OBJECT && sym->st_size >= sizeof(uint64_t) &&
	    sym->st_size <= 65536u) {
		*src = "exported table object size";
		return (size_t)sym->st_size;
	}
#else
	(void)nd;
#endif
	*src = "unknown";
	return 0;
}

//! True when the loaded table provably holds the entry at @p offset (see above).
bool
neurd_table_has(struct NeurD const *nd, uint64_t introduced, size_t offset)
{
	if (nd == nullptr || nd->version < introduced) {
		return false;
	}
	if (g_table_bytes != 0) {
		return offset + sizeof(void *) <= g_table_bytes;
	}
	return nd->version > introduced;
}

/*
 *
 * Constants (the Windows module's values where the knob exists there too).
 *
 */

constexpr float kDefaultDepthGain = 2.0f;
constexpr int32_t kDefaultDilate = 2;
constexpr float kDefaultConvGain = 0.4f;
constexpr float kDefaultViewGain = 1.0f;
constexpr float kDefaultYGain = 1.0f;
constexpr float kDefaultZGain = 0.5f;
constexpr float kDefaultReliefM = 0.08f;
constexpr float kDefaultMetricReliefMaxM = 0.3f;
constexpr uint64_t kDefaultMinNeurDVersion = NEURD_MAKE_VERSION(0, 4, 6);
//! First NeurD with per-stream properties (NeurD_set_stream_prop_*).
constexpr uint64_t kStreamPropsVersion = NEURD_MAKE_VERSION(0, 4, 9);
constexpr uint64_t kActivationRetryMs = 15000;
#ifdef __APPLE__
constexpr const char *kLibName = "libNeurD.dylib";
//! Where the NeurD runtime .pkg installs (media_sdk sdk/CMakeLists.txt NEURD_MACOS_INSTALL_DIR).
constexpr const char *kMachineRoot = "/Library/Application Support/Immersity/NeurD-Runtime";
//! Per user, under ~/Library/Application Support: the machine root's twin.
constexpr const char *kUserSubdir = "Immersity/NeurD-Runtime";
constexpr const char *kUserRootDesc = "~/Library/Application Support";
constexpr const char *kLibPathVar = "DYLD_LIBRARY_PATH";
#else
constexpr const char *kLibName = "libNeurD.so";
//! Where the neurd-runtime .deb installs (media_sdk package.sh / NEURD_LINUX_INSTALL_DIR).
constexpr const char *kMachineRoot = "/opt/immersity/neurd-runtime";
constexpr const char *kUserSubdir = "LeiaInc/NeurD-Runtime";
constexpr const char *kUserRootDesc = "~/.local/share";
constexpr const char *kLibPathVar = "LD_LIBRARY_PATH";
#endif

#define LIFT_WARN_ONCE(...)                                                                                    \
	do {                                                                                                   \
		static std::atomic<bool> warned_{false};                                                       \
		if (!warned_.exchange(true)) {                                                                 \
			U_LOG_W(__VA_ARGS__);                                                                  \
		}                                                                                              \
	} while (0)

uint64_t
now_ms()
{
	return (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
	           std::chrono::steady_clock::now().time_since_epoch())
	    .count();
}

uint64_t
now_ns()
{
	return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
	           std::chrono::steady_clock::now().time_since_epoch())
	    .count();
}

inline float
clampf(float v, float lo, float hi)
{
	return v < lo ? lo : (v > hi ? hi : v);
}

const char *
status_str(enum NeurD_status s)
{
	switch (s) {
	case NEURD_SUCCESS: return "SUCCESS";
	case NEURD_IN_PROGRESS: return "IN_PROGRESS";
	case NEURD_GENERIC_ERROR: return "GENERIC_ERROR";
	case NEURD_INVALID_ARG: return "INVALID_ARG";
	case NEURD_INVALID_LICENSE: return "INVALID_LICENSE";
	case NEURD_UNAVAILABLE_OUTDATED_RUNTIME: return "UNAVAILABLE_OUTDATED_RUNTIME";
	case NEURD_NOT_INITIALIZED: return "NOT_INITIALIZED";
	case NEURD_LICENSE_NETWORK_ERROR: return "LICENSE_NETWORK_ERROR";
	case NEURD_INVALID_MODEL: return "INVALID_MODEL";
	case NEURD_FILESYSTEM_ERROR: return "FILESYSTEM_ERROR";
	case NEURD_NETWORK_ERROR: return "NETWORK_ERROR";
	case NEURD_ABORTED: return "ABORTED";
	default: return "UNKNOWN";
	}
}

//! NEURD_BACKEND_COREML (NeurD >= 0.5.2, macOS): by value, so headers older than it still build.
constexpr int kBackendCoreML = 3;

const char *
backend_str(enum NeurD_backend b)
{
	switch ((int)b) {
	case NEURD_BACKEND_CUDA: return "cuda";
	case NEURD_BACKEND_DIRECTML: return "directml";
	case NEURD_BACKEND_OPENVINO: return "openvino";
	case kBackendCoreML: return "coreml";
	default: return "unknown";
	}
}

/*
 *
 * Settings (the provider's host->get_setting only, spec §2.4).
 *
 */

leia_lift_neurd_setting_fn g_setting_reader = nullptr;

bool
setting_lookup(const char *key, char *out, size_t cap)
{
	if (cap == 0) {
		return false;
	}
	out[0] = '\0';
	if (g_setting_reader == nullptr || !g_setting_reader(key, out, (uint32_t)cap)) {
		out[0] = '\0';
		return false;
	}
	out[cap - 1] = '\0';
	return out[0] != '\0';
}

constexpr int kBackendAuto = -1;

struct knobs
{
	bool enabled = true;
	int backend = kBackendAuto;
	//! 1080p, not the Windows module's 720p: NeurD's CPU path renders the views at
	//! the autoscaled size, and a smaller frame than the input costs a CPU resample
	//! back up to the target (measured: +45 ms per 1080p frame); inference runs at
	//! the model's own size either way.
	int32_t autoscaling = NEURD_INPUT_AUTOSCALING_1080P;
	float depth_gain = kDefaultDepthGain;
	int32_t dilate = kDefaultDilate;
	float conv_gain = kDefaultConvGain;
	uint64_t min_version = kDefaultMinNeurDVersion;
	int32_t video_model = NEURD_MODEL_VIDEO_RELATIVE_FAST;
	// The Windows module's look-around knobs (same names, ranges and defaults).
	float view_gain = kDefaultViewGain;
	float y_gain = kDefaultYGain;
	float z_gain = kDefaultZGain;
	bool offaxis = true;
	//! Pipeline: NEURD_PROP_PIPELINE on the GPU lane's streams (infer N while N-1 renders). Default on.
	bool pipeline = true;
	float relief_m = kDefaultReliefM;
	float metric_relief_max_m = kDefaultMetricReliefMaxM;
	//! SignatureCheck: auto (the policy in leia_neurd_sig.h) | enforce | audit.
	enum leia_sig_mode sig_mode = LEIA_SIG_MODE_AUTO;
};

bool
parse_float_in(const char *v, float lo, float hi, float *out)
{
	char *end = nullptr;
	const float f = std::strtof(v, &end);
	if (end == v || *end != '\0' || !std::isfinite(f) || f < lo || f > hi) {
		return false;
	}
	*out = f;
	return true;
}

bool
parse_version(const char *v, uint64_t *out)
{
	unsigned a = 0, b = 0, c = 0;
	if (std::sscanf(v, "%u.%u.%u", &a, &b, &c) != 3) {
		return false;
	}
	*out = NEURD_MAKE_VERSION(a, b, c);
	return true;
}

knobs
read_knobs()
{
	knobs k;
	char v[128];
	if (setting_lookup("Enable", v, sizeof(v))) {
		k.enabled = !(strcmp(v, "0") == 0 || strcasecmp(v, "false") == 0 || strcasecmp(v, "off") == 0);
	}
	if (setting_lookup("Backend", v, sizeof(v))) {
		if (strcasecmp(v, "auto") == 0) {
			k.backend = kBackendAuto;
		} else if (strcasecmp(v, "openvino") == 0) {
			k.backend = NEURD_BACKEND_OPENVINO;
		} else if (strcasecmp(v, "cuda") == 0) {
			k.backend = NEURD_BACKEND_CUDA;
		} else if (strcasecmp(v, "coreml") == 0) {
			k.backend = kBackendCoreML;
		} else {
			U_LOG_W("Leia conversion: Backend='%s' not recognised (auto | openvino | cuda | coreml) — auto", v);
		}
	}
	if (setting_lookup("Scale", v, sizeof(v))) {
		if (strcasecmp(v, "none") == 0 || strcasecmp(v, "native") == 0 || strcmp(v, "0") == 0) {
			k.autoscaling = NEURD_INPUT_AUTOSCALING_NONE;
		} else if (strcasecmp(v, "720") == 0 || strcasecmp(v, "720p") == 0) {
			k.autoscaling = NEURD_INPUT_AUTOSCALING_720P;
		} else if (strcasecmp(v, "1080") == 0 || strcasecmp(v, "1080p") == 0) {
			k.autoscaling = NEURD_INPUT_AUTOSCALING_1080P;
		} else if (strcasecmp(v, "1440") == 0 || strcasecmp(v, "1440p") == 0) {
			k.autoscaling = NEURD_INPUT_AUTOSCALING_1440P;
		} else {
			U_LOG_W("Leia conversion: Scale='%s' not recognised (none | 720p | 1080p | 1440p) — 1080p", v);
		}
	}
	if (setting_lookup("DepthGain", v, sizeof(v)) && !parse_float_in(v, 0.0f, 10.0f, &k.depth_gain)) {
		U_LOG_W("Leia conversion: DepthGain='%s' not in [0, 10] — %.1f", v, (double)kDefaultDepthGain);
		k.depth_gain = kDefaultDepthGain;
	}
	if (setting_lookup("Dilate", v, sizeof(v))) {
		char *end = nullptr;
		const long d = std::strtol(v, &end, 10);
		if (end != v && *end == '\0' && d >= 0 && d <= 16) {
			k.dilate = (int32_t)d;
		} else {
			U_LOG_W("Leia conversion: Dilate='%s' not in [0, 16] — %d", v, (int)kDefaultDilate);
		}
	}
	if (setting_lookup("ConvGain", v, sizeof(v)) && !parse_float_in(v, -2.0f, 2.0f, &k.conv_gain)) {
		U_LOG_W("Leia conversion: ConvGain='%s' not in [-2, 2] — %.1f", v, (double)kDefaultConvGain);
		k.conv_gain = kDefaultConvGain;
	}
	if (setting_lookup("MinVersion", v, sizeof(v)) && !parse_version(v, &k.min_version)) {
		U_LOG_W("Leia conversion: MinVersion='%s' is not x.y.z — 0.4.6", v);
		k.min_version = kDefaultMinNeurDVersion;
	}
	if (setting_lookup("VideoModel", v, sizeof(v))) {
		k.video_model = strcasecmp(v, "metric") == 0 ? NEURD_MODEL_VIDEO_METRIC_QUALITY : NEURD_MODEL_VIDEO_RELATIVE_FAST;
	}
	struct fknob
	{
		const char *key;
		float lo, hi, def;
		float *dst;
	};
	const fknob fk[] = {
	    {"ViewGain", 0.0f, 10.0f, kDefaultViewGain, &k.view_gain},
	    {"YGain", 0.0f, 10.0f, kDefaultYGain, &k.y_gain},
	    {"ZGain", -2.0f, 2.0f, kDefaultZGain, &k.z_gain},
	    {"ReliefDepthM", 0.001f, 5.0f, kDefaultReliefM, &k.relief_m},
	    {"MetricReliefMaxM", 0.001f, 50.0f, kDefaultMetricReliefMaxM, &k.metric_relief_max_m},
	};
	for (const fknob &f : fk) {
		if (setting_lookup(f.key, v, sizeof(v)) && !parse_float_in(v, f.lo, f.hi, f.dst)) {
			U_LOG_W("Leia conversion: %s='%s' not in [%g, %g] — %g", f.key, v, (double)f.lo, (double)f.hi,
			        (double)f.def);
			*f.dst = f.def;
		}
	}
	if (setting_lookup("OffAxis", v, sizeof(v))) {
		k.offaxis = !(strcmp(v, "0") == 0 || strcasecmp(v, "false") == 0 || strcasecmp(v, "off") == 0);
	}
	if (setting_lookup("Pipeline", v, sizeof(v))) {
		k.pipeline = !(strcmp(v, "0") == 0 || strcasecmp(v, "false") == 0 || strcasecmp(v, "off") == 0);
	}
	if (setting_lookup("SignatureCheck", v, sizeof(v)) && !leia_sig_parse_mode(v, &k.sig_mode)) {
		U_LOG_W("Leia conversion: SignatureCheck='%s' not recognised (auto | enforce | audit) — auto", v);
		k.sig_mode = LEIA_SIG_MODE_AUTO;
	}
	return k;
}

/*
 *
 * Discovery (no load).
 *
 */

bool
is_file(const std::string &p)
{
	struct stat st;
	return !p.empty() && stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

bool
is_dir(const std::string &p)
{
	struct stat st;
	return !p.empty() && stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

//! @p p names the library itself or a directory holding it; the library's path or "".
std::string
lib_at(const std::string &p)
{
	if (is_file(p)) {
		return p;
	}
	if (is_dir(p)) {
		const std::string f = p + "/" + kLibName;
		return is_file(f) ? f : std::string();
	}
	return std::string();
}

std::string
neurd_resolve(const char **where)
{
	char v[PATH_MAX];
	if (setting_lookup("NeurDPath", v, sizeof(v))) {
		*where = "NeurDPath setting";
		return lib_at(v); // pinned: nothing else is looked at
	}
	{
		const std::string f = lib_at(kMachineRoot);
		if (!f.empty()) {
			*where = "runtime package";
			return f;
		}
	}
	if (const char *np = std::getenv("NEURD_PATH"); np != nullptr && np[0] != '\0') {
		const std::string f = lib_at(np);
		if (!f.empty()) {
			*where = "NEURD_PATH";
			return f;
		}
	}
	if (const char *ld = std::getenv(kLibPathVar); ld != nullptr && ld[0] != '\0') {
		std::string all(ld);
		size_t at = 0;
		while (at <= all.size()) {
			const size_t colon = all.find(':', at);
			const std::string dir = all.substr(at, colon == std::string::npos ? std::string::npos : colon - at);
			const std::string f = dir.empty() ? std::string() : lib_at(dir);
			if (!f.empty()) {
				*where = kLibPathVar;
				return f;
			}
			if (colon == std::string::npos) {
				break;
			}
			at = colon + 1;
		}
	}
	{
		std::string root;
#ifdef __APPLE__
		if (const char *home = std::getenv("HOME"); home != nullptr && home[0] == '/') {
			root = std::string(home) + "/Library/Application Support";
		}
#else
		const char *xdg = std::getenv("XDG_DATA_HOME");
		if (xdg != nullptr && xdg[0] == '/') {
			root = xdg;
		} else if (const char *home = std::getenv("HOME"); home != nullptr && home[0] == '/') {
			root = std::string(home) + "/.local/share";
		}
#endif
		if (!root.empty()) {
			const std::string f = lib_at(root + "/" + kUserSubdir);
			if (!f.empty()) {
				*where = "per-user install";
				return f;
			}
		}
	}
	*where = "not found";
	return std::string();
}

//! VERSION.txt next to the library: "x.y.z[-pre][+build.hash]".
bool
read_install_version(const std::string &lib, uint32_t *maj, uint32_t *min, uint32_t *pat, char *full, size_t cap)
{
	const size_t slash = lib.rfind('/');
	const std::string path = (slash == std::string::npos ? std::string(".") : lib.substr(0, slash)) + "/VERSION.txt";
	FILE *f = std::fopen(path.c_str(), "r");
	if (f == nullptr) {
		return false;
	}
	char line[96] = {};
	const bool got = std::fgets(line, sizeof(line), f) != nullptr;
	std::fclose(f);
	unsigned a = 0, b = 0, c = 0;
	if (!got || std::sscanf(line, "%u.%u.%u", &a, &b, &c) != 3) {
		return false;
	}
	*maj = a;
	*min = b;
	*pat = c;
	line[strcspn(line, "\r\n")] = '\0';
	snprintf(full, cap, "%s", line);
	return true;
}

/*
 *
 * Signature check before the load (leia_neurd_sig.h).
 *
 */

/*!
 * Verify @p path and apply the policy. True = load @p load_path (the resolved
 * file that was checked). False = refused. Each distinct outcome for a path is
 * logged once (warm is retried).
 */
bool
neurd_signature_gate(const std::string &path, enum leia_sig_mode mode, std::string *load_path)
{
	struct leia_sig_report rep;
	leia_sig_check_posix(path.c_str(), kLeiaNeurdPublicKeys, kLeiaNeurdPublicKeyCount, 0u, nullptr, &rep);
	const enum leia_sig_status status = leia_sig_report_status(&rep);
	const std::string resolved = rep.resolved[0] != '\0' ? std::string(rep.resolved) : path;

	// The pre-load version, trusted only from a root-only VERSION.txt next to a
	// root-only library: a version claimed anywhere else cannot lower the bar.
	uint32_t ma = 0, mi = 0, pa = 0;
	char full[48] = {};
	bool version_trusted = false;
	if (rep.location_ok && read_install_version(resolved, &ma, &mi, &pa, full, sizeof(full))) {
		const std::string vfile = resolved.substr(0, resolved.rfind('/')) + "/VERSION.txt";
		char vreal[PATH_MAX];
		version_trusted =
		    realpath(vfile.c_str(), vreal) != nullptr && leia_sig_location_ok(vreal, 0u, nullptr, nullptr, 0);
	}
	const char *why = "";
#ifdef __APPLE__
	(void)version_trusted;
	const enum leia_sig_policy policy = leia_sig_decide_macos(mode, rep.has_manifest, rep.location_ok, &why);
#else
	const enum leia_sig_policy policy =
	    leia_sig_decide(mode, false, rep.has_manifest, version_trusted, LEIA_SIG_VERSION(ma, mi, pa),
	                    (uint64_t)LEIA_NEURD_MIN_SIGNED_VERSION_LINUX, &why);
#endif
	const bool admit = leia_sig_admit(policy, status);

	static std::mutex warned_mtx;
	static std::string warned;
	char key[PATH_MAX + 32];
	snprintf(key, sizeof(key), "%s|%d|%d", resolved.c_str(), (int)status, (int)policy);
	bool first = false;
	{
		std::lock_guard<std::mutex> lk(warned_mtx);
		first = warned != key;
		warned = key;
	}
	if (first) {
		const char *loc = rep.location_ok ? "" : rep.location_why;
		if (!admit) {
			U_LOG_W("Leia conversion: REFUSED %s at %s: %s%s%s (policy: enforce, because %s). "
			        "Install the Leia conversion runtime from its package; for development only, "
			        "SignatureCheck=audit loads it anyway",
			        kLibName, resolved.c_str(), leia_sig_status_str(status), loc[0] != '\0' ? ": " : "", loc, why);
		} else if (status != LEIA_SIG_OK) {
			U_LOG_W("Leia conversion: %s at %s is NOT verified: %s%s%s; loading it anyway (policy: "
			        "audit, because %s)",
			        kLibName, resolved.c_str(), leia_sig_status_str(status), loc[0] != '\0' ? ": " : "", loc, why);
		} else {
			U_LOG_W("Leia conversion: %s at %s verified (signed by Leia, root-owned directory)", kLibName,
			        resolved.c_str());
		}
	}
	*load_path = resolved;
	return admit;
}

/*
 *
 * Process-wide NeurD state.
 *
 */

struct global
{
	std::mutex mtx; //!< everything below
	void *lib = nullptr;
	struct NeurD const *nd = nullptr;
	uint32_t module_status = LEIA_LIFT_MODULE_UNKNOWN;
	bool network_retry = false;
	bool recheckable = false;
	char version[48] = {};
	char detail[96] = {};
	char backend[32] = {};
	bool stream_props = false;
	//! NeurD_convert_stream_cpu_ex is present (NeurD >= 0.5.0 and a provider built
	//! against its header): look-around, the off-axis camera, float depth.
	bool cpu_ex = false;
	//! cpu_ex's float depth: the OpenVINO backend reads its raw output back.
	bool float_depth = false;
	//! The off-axis camera worked (or was not tried yet): false once NeurD said its
	//! process has no GL view renderer (then the dimensionless camera).
	bool offaxis_ok = true;
	//! NeurD_convert_stream_vk_ex is present and the active backend imports
	//! OPAQUE_FD RGBA8 rows (NeurD_get_vk_caps): the runtime's GPU lane.
	bool vk = false;
	//! ...and returns the float depth of the same inference on it (NeurD >= 0.5.2,
	//! NeurD_vk_caps::depth_pix_fmts): resampled into an R32F target of the runtime's.
	bool vk_depth = false;
	//! NeurD_convert_stream_mtl_ex is present and the active backend imports RGBA8 /
	//! BGRA8 IOSurfaces (NeurD_get_mtl_caps): the runtime's macOS GPU lane.
	bool mtl = false;
	uint64_t latency_ns = 0;
	uint64_t next_retry_ms = 0;
	knobs k;
	std::string loaded_path;
	// Last process-wide values written (so a convert re-sets only what moved).
	bool p_valid = false;
	//! TimingLog for the plane line (plane_log_period_s); -1 = not read since the last activation.
	int64_t plane_log_period_s = -1;
	int32_t p_autoscale = -1;
	int32_t p_inpaint = -1, p_autoconv = -1, p_dilate = -1;
	float p_gain = NAN, p_conv = NAN;
};

global g;

//! NeurD's licence line. Its own lock: NeurD logs from its worker thread while
//! activate() holds g.mtx and waits for NeurD_init on that same worker.
std::mutex g_licence_mtx;
char g_licence[64] = {};

#ifdef DXR_LEIA_NEURD_HAS_VK
/*!
 * GPU images imported into NeurD, by the runtime's import_key ("runtime-unique per
 * allocation", never 0: the host tags every key). Imported once and reused;
 * least recently used out past the cap, everything out when the last stream
 * goes. A hit is also checked against the image's size, stride and allocation, so
 * a key that ever came back for other memory is re-imported, never written
 * through a stale import. g.mtx.
 */
struct vk_import
{
	uint64_t key;
	uint32_t usage;
	uint32_t width, height, stride;
	uint64_t allocation_size;
	struct NeurD_vk_image *img;
	uint64_t last_use;
};
//! Cache entries per live stream: its two input slots and three output sets
//! (displayxr-runtime#2954) of views and, with aux depth, depth, with room for a
//! reallocation in flight. Fewer would re-import an image every frame once a
//! second stream runs.
constexpr size_t kVkImportsPerStream = 12;
std::vector<vk_import> g_vk_cache;
uint64_t g_vk_tick = 0;

void
vk_release_all_locked()
{
	for (auto &e : g_vk_cache) {
		if (g.nd != nullptr && e.img != nullptr) {
			NeurD_release_vk_image(g.nd, e.img);
		}
	}
	g_vk_cache.clear();
}

//! Evicts least recently used imports until the cache holds at most @p cap. g.mtx held.
void
vk_trim_locked(size_t cap)
{
	while (g_vk_cache.size() > cap) {
		auto lru = g_vk_cache.begin();
		for (auto it = g_vk_cache.begin(); it != g_vk_cache.end(); ++it) {
			if (it->last_use < lru->last_use) {
				lru = it;
			}
		}
		NeurD_release_vk_image(g.nd, lru->img);
		g_vk_cache.erase(lru);
	}
}

//! The NeurD import of @p im for @p usage (importing it the first time), the cache
//! holding up to kVkImportsPerStream per live stream. g.mtx held.
struct NeurD_vk_image *
vk_import_locked(const struct leia_conv_vk_image *im, uint32_t usage, size_t live_streams)
{
	if (im->key == 0) {
		static bool logged = false;
		if (!logged) {
			logged = true;
			U_LOG_W("Leia conversion: GPU image without an import_key: not converted on the GPU lane");
		}
		return nullptr;
	}
	for (auto it = g_vk_cache.begin(); it != g_vk_cache.end(); ++it) {
		if (it->key != im->key || it->usage != usage) {
			continue;
		}
		if (it->width == im->width && it->height == im->height && it->stride == im->stride &&
		    it->allocation_size == im->allocation_size) {
			it->last_use = ++g_vk_tick;
			return it->img;
		}
		// Same key, other memory: the old import is stale.
		NeurD_release_vk_image(g.nd, it->img);
		g_vk_cache.erase(it);
		break;
	}
	vk_trim_locked(std::max<size_t>(1, live_streams) * kVkImportsPerStream - 1); // room for this one
	struct NeurD_vk_image_desc d = {};
	d.struct_size = (uint32_t)sizeof(d);
	d.handle_type = NEURD_VK_HANDLE_OPAQUE_FD;
	d.handle = (uint64_t)(uint32_t)im->fd; // borrowed: NeurD duplicates it
	d.allocation_size = im->allocation_size;
	d.offset = 0;
	d.width = (int32_t)im->width;
	d.height = (int32_t)im->height;
	d.stride = (int32_t)im->stride;
#ifdef DXR_LEIA_NEURD_HAS_VK_DEPTH
	d.pix_fmt = usage == NEURD_VK_USAGE_DEPTH ? NEURD_PIXEL_FORMAT_R32F : NEURD_PIXEL_FORMAT_RGBA8;
#else
	d.pix_fmt = NEURD_PIXEL_FORMAT_RGBA8;
#endif
	d.drm_modifier = NEURD_DRM_FORMAT_MOD_LINEAR;
	d.usage = usage;
	d.flags = 0; // the runtime's POSIX lane memory is never a dedicated allocation
	struct NeurD_vk_image *img = nullptr;
	const enum NeurD_status st = NeurD_import_vk_image(g.nd, &d, &img);
	if (st != NEURD_SUCCESS || img == nullptr) {
		// A failing import is retried every frame: log the first and then every 300th.
		static uint32_t failures = 0;
		if (++failures == 1 || failures % 300 == 0) {
			U_LOG_W("Leia conversion: NeurD_import_vk_image (%ux%u stride %u, %llu bytes, %s) -> %s (%u failure(s))",
			        im->width, im->height, im->stride, (unsigned long long)im->allocation_size,
			        usage == NEURD_VK_USAGE_INPUT ? "input" : usage == NEURD_VK_USAGE_VIEWS ? "views" : "depth",
			        status_str(st), failures);
		}
		return nullptr;
	}
	g_vk_cache.push_back({im->key, usage, im->width, im->height, im->stride, im->allocation_size, img, ++g_vk_tick});
	return img;
}
#endif

#ifdef DXR_LEIA_NEURD_HAS_MTL
/*!
 * IOSurfaces imported into NeurD, by the runtime's import_key, the _vk cache's
 * rules: imported once and reused, least recently used out past the cap,
 * everything out when the last stream goes. A hit is also checked against the
 * surface and its size, so a key that came back for another surface is
 * re-imported. NeurD keeps its own reference to each imported surface. g.mtx.
 */
struct mtl_import
{
	uint64_t key;
	uint32_t usage;
	uint32_t width, height;
	void *surface;
	int32_t pix_fmt; //!< NeurD_mtl_image_info::pix_fmt
	struct NeurD_mtl_image *img;
	uint64_t last_use;
};
//! Cache entries per live stream: its input slots and the host's output sets (as kVkImportsPerStream).
constexpr size_t kMtlImportsPerStream = 12;
std::vector<mtl_import> g_mtl_cache;
uint64_t g_mtl_tick = 0;

void
mtl_release_all_locked()
{
	for (auto &e : g_mtl_cache) {
		if (g.nd != nullptr && e.img != nullptr) {
			NeurD_release_mtl_image(g.nd, e.img);
		}
	}
	g_mtl_cache.clear();
}

//! Evicts least recently used imports until the cache holds at most @p cap. g.mtx held.
void
mtl_trim_locked(size_t cap)
{
	while (g_mtl_cache.size() > cap) {
		auto lru = g_mtl_cache.begin();
		for (auto it = g_mtl_cache.begin(); it != g_mtl_cache.end(); ++it) {
			if (it->last_use < lru->last_use) {
				lru = it;
			}
		}
		NeurD_release_mtl_image(g.nd, lru->img);
		g_mtl_cache.erase(lru);
	}
}

//! The NeurD import of @p im for @p usage (and its pixel format), importing it the first time. g.mtx held.
struct NeurD_mtl_image *
mtl_import_locked(const struct leia_conv_mtl_image *im, uint32_t usage, size_t live_streams, int32_t *out_pix_fmt)
{
	if (im->key == 0 || im->surface == nullptr) {
		LIFT_WARN_ONCE("Leia conversion: IOSurface without an import_key: not converted on the GPU lane");
		return nullptr;
	}
	for (auto it = g_mtl_cache.begin(); it != g_mtl_cache.end(); ++it) {
		if (it->key != im->key || it->usage != usage) {
			continue;
		}
		if (it->surface == im->surface && it->width == im->width && it->height == im->height) {
			it->last_use = ++g_mtl_tick;
			if (out_pix_fmt != nullptr) {
				*out_pix_fmt = it->pix_fmt;
			}
			return it->img;
		}
		NeurD_release_mtl_image(g.nd, it->img); // same key, another surface: stale
		g_mtl_cache.erase(it);
		break;
	}
	mtl_trim_locked(std::max<size_t>(1, live_streams) * kMtlImportsPerStream - 1); // room for this one
	struct NeurD_mtl_image_desc d = {};
	d.struct_size = (uint32_t)sizeof(d);
	d.handle_type = NEURD_MTL_HANDLE_IOSURFACE;
	d.handle = (uint64_t)(uintptr_t)im->surface; // borrowed: NeurD keeps its own reference
	d.usage = usage;
	d.device.type = NEURD_DEVICE_ID_NONE; // Apple Silicon: every surface is reachable
	struct NeurD_mtl_image_info info = {};
	info.struct_size = (uint32_t)sizeof(info);
	struct NeurD_mtl_image *img = nullptr;
	const enum NeurD_status st = NeurD_import_mtl_image(g.nd, &d, &img, &info);
	if (st != NEURD_SUCCESS || img == nullptr) {
		static uint32_t failures = 0;
		if (++failures == 1 || failures % 300 == 0) {
			U_LOG_W("Leia conversion: NeurD_import_mtl_image (%ux%u, %s) -> %s (%u failure(s))", im->width,
			        im->height, usage == NEURD_MTL_USAGE_INPUT ? "input" : "views", status_str(st), failures);
		}
		return nullptr;
	}
	g_mtl_cache.push_back({im->key, usage, im->width, im->height, im->surface, info.pix_fmt, img, ++g_mtl_tick});
	if (out_pix_fmt != nullptr) {
		*out_pix_fmt = info.pix_fmt;
	}
	return img;
}
#endif

void
neurd_log_cb(const char *msg, int size)
{
	if (msg == nullptr || size <= 0) {
		return;
	}
	while (size > 0 && (msg[size - 1] == '\n' || msg[size - 1] == '\r')) {
		size--;
	}
	const std::string line(msg, (size_t)size);
	const size_t at = line.find("License:");
	if (at != std::string::npos) {
		std::lock_guard<std::mutex> lock(g_licence_mtx);
		snprintf(g_licence, sizeof(g_licence), "%s", line.c_str() + at);
	}
	U_LOG_I("NeurD: %.*s", size, msg);
}

void
set_failed(uint32_t status, bool recheckable, const char *fmt, ...) __attribute__((format(printf, 3, 4)));

void
set_failed(uint32_t status, bool recheckable, const char *fmt, ...)
{
	// Caller holds g.mtx.
	g.module_status = status;
	g.recheckable = recheckable;
	g.network_retry = false;
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(g.detail, sizeof(g.detail), fmt, ap);
	va_end(ap);
}

} // namespace

/*
 *
 * The leia_lift_neurd.h lifecycle (the subset the conversion provider uses).
 *
 */

struct lift_stream
{
	uint64_t id;
	uint32_t mode;
	struct NeurD_stream *ns;
	bool sp_off;      //!< per-stream props refused once: process-wide from then on
	bool sp_conv_set; //!< CONVERGENCE overridden once (NeurD keeps a per-stream auto result after that)
	int32_t sp_inpaint = -1, sp_autoconv = -1, sp_dilate = -1;
	int32_t sp_pipeline = -1; //!< NEURD_PROP_PIPELINE as last set on this stream (-1 = not yet)
	float sp_gain = NAN, sp_conv = NAN;
	// The Windows module's per-stream camera state.
	bool aux_depth = false;     //!< the runtime asked for the depth of the same inference
	bool retain = false;        //!< convert with want_depth (aux depth, or the metric off-axis scale)
	float auto_zero_h = 0.0f;   //!< NeurD's own auto-convergence (last convert) as h0; 0 = unknown
	float metric_scale = 0.0f;  //!< metric model's inverse_depth_scale once seen; 0 = relative / unknown
	uint32_t cam_logged = ~0u;  //!< camera path last logged
	uint32_t vp_logged = ~0u;   //!< viewpoint contract last logged
	bool vk_depth_off = false;  //!< a GPU-lane depth request cost a frame: no more on this stream
	bool depth_valid = false;   //!< depth_out describes the last convert's depth
	struct leia_lift_neurd_depth depth_out = {};
	// TimingLog diagnostics (plane_record): where the off-axis screen plane sat over the window.
	uint64_t plane_window_ns = 0;
	uint32_t plane_n = 0;
	float plane_min_mm = 0.0f, plane_max_mm = 0.0f, plane_relief_mm = 0.0f;
	double plane_sum_mm = 0.0; //!< a TimingLog window can hold up to an hour of frames
	float nd_conv_min = 0.0f, nd_conv_max = 0.0f;
	uint32_t nd_conv_n = 0; //!< frames of the window where NeurD said its convergence
	bool plane_auto = false;
};

struct leia_lift_neurd
{
	std::vector<lift_stream> streams;
	uint64_t next_id = 0;
};

extern "C" void
leia_lift_neurd_set_setting_reader(leia_lift_neurd_setting_fn fn)
{
	g_setting_reader = fn;
}

extern "C" void
leia_lift_neurd_set_manual_activation(bool manual)
{
	(void)manual; // the POSIX arm only ever activates manually (warm)
}

extern "C" struct leia_lift_neurd *
leia_lift_neurd_create(void)
{
	return new (std::nothrow) leia_lift_neurd();
}

extern "C" void
leia_lift_neurd_destroy(struct leia_lift_neurd **lift)
{
	if (lift == nullptr || *lift == nullptr) {
		return;
	}
	struct leia_lift_neurd *l = *lift;
	while (!l->streams.empty()) {
		leia_lift_neurd_stream_destroy(l, l->streams.back().id);
	}
	delete l;
	*lift = nullptr;
}

extern "C" bool
leia_lift_neurd_probe_presence(struct leia_lift_neurd *lift, struct leia_lift_neurd_presence *out)
{
	(void)lift;
	if (out == nullptr) {
		return false;
	}
	*out = {};
	const knobs k = read_knobs();
	out->enabled = k.enabled;
	out->min_major = (uint32_t)NEURD_GET_VERSION_MAJOR(k.min_version);
	out->min_minor = (uint32_t)NEURD_GET_VERSION_MINOR(k.min_version);
	out->min_patch = (uint32_t)NEURD_GET_VERSION_PATCH(k.min_version);
	if (!k.enabled) {
		return true;
	}
	const char *where = "?";
	const std::string path = neurd_resolve(&where);
	snprintf(out->where, sizeof(out->where), "%s", where);
	if (path.empty()) {
		return true;
	}
	out->found = true;
	snprintf(out->path, sizeof(out->path), "%s", path.c_str());
	char full[48] = {};
	if (read_install_version(path, &out->ver_major, &out->ver_minor, &out->ver_patch, full, sizeof(full))) {
		out->have_version = true;
		const uint64_t v = NEURD_MAKE_VERSION(out->ver_major, out->ver_minor, out->ver_patch);
		out->too_old = v < k.min_version;
		// NeurD owns AUTO on the cpu_ex path only (see leia_lift_neurd_get_status).
#ifdef DXR_LEIA_NEURD_HAS_CPU_EX
		out->own_autoconv = v >= NEURD_convert_stream_cpu_ex_INTRODUCED_IN;
#else
		out->own_autoconv = false;
#endif
	}
	return true;
}

extern "C" uint32_t
leia_lift_neurd_activate(struct leia_lift_neurd *lift)
{
	(void)lift;
	std::lock_guard<std::mutex> lock(g.mtx);
	if (g.module_status == LEIA_LIFT_MODULE_READY) {
		return g.module_status;
	}
	if (g.nd == nullptr && g.lib != nullptr) {
		return g.module_status; // a refused library stays mapped: needs a process restart
	}
	if (g.network_retry && now_ms() < g.next_retry_ms) {
		return g.module_status;
	}
	g.k = read_knobs();
	if (!g.k.enabled) {
		g.module_status = LEIA_LIFT_MODULE_DISABLED;
		snprintf(g.detail, sizeof(g.detail), "turned off (Enable=0)");
		return g.module_status;
	}

	if (g.nd == nullptr) {
		const char *where = "?";
		const std::string path = neurd_resolve(&where);
		if (path.empty()) {
			set_failed(LEIA_LIFT_MODULE_ABSENT, true, "The Leia conversion runtime is not installed.");
			U_LOG_W("Leia conversion: %s not found (NeurDPath / %s / NEURD_PATH / %s / %s/%s)", kLibName,
			        kMachineRoot, kLibPathVar, kUserRootDesc, kUserSubdir);
			return g.module_status;
		}
		uint32_t fma = 0, fmi = 0, fpa = 0;
		char full[48] = {};
		if (read_install_version(path, &fma, &fmi, &fpa, full, sizeof(full)) &&
		    NEURD_MAKE_VERSION(fma, fmi, fpa) < g.k.min_version) {
			set_failed(LEIA_LIFT_MODULE_TOO_OLD, true,
			           "The Leia conversion runtime %u.%u.%u is older than the minimum %u.%u.%u", fma, fmi, fpa,
			           (unsigned)NEURD_GET_VERSION_MAJOR(g.k.min_version),
			           (unsigned)NEURD_GET_VERSION_MINOR(g.k.min_version),
			           (unsigned)NEURD_GET_VERSION_PATCH(g.k.min_version));
			U_LOG_W("Leia conversion: %s", g.detail);
			return g.module_status;
		}
		// Verified before any of its code runs; the checked file is the one loaded.
		std::string load_path;
		if (!neurd_signature_gate(path, g.k.sig_mode, &load_path)) {
			set_failed(LEIA_LIFT_MODULE_LOAD_FAILED, true, "The Leia conversion runtime failed its signature check");
			return g.module_status;
		}
		void *lib = dlopen(load_path.c_str(), RTLD_NOW | RTLD_LOCAL);
		if (lib == nullptr) {
			const char *e = dlerror();
			set_failed(LEIA_LIFT_MODULE_LOAD_FAILED, true, "The Leia conversion runtime was found but failed to load");
			U_LOG_W("Leia conversion: %s at %s (%s) failed to load: %s", kLibName, path.c_str(), where,
			        e != nullptr ? e : "?");
			return g.module_status;
		}
		auto load = reinterpret_cast<PFN_NeurD_load>(dlsym(lib, "NeurD_load"));
		struct NeurD_load_request req = {NEURD_VERSION};
		struct NeurD const *nd = load != nullptr ? load(&req) : nullptr;
		g.lib = lib; // never dlclose'd from here on: NeurD may have spun threads
		if (nd == nullptr) {
			set_failed(LEIA_LIFT_MODULE_LOAD_FAILED, false, "The Leia conversion runtime has no usable entry point");
			U_LOG_W("Leia conversion: %s (%s)", g.detail, path.c_str());
			return g.module_status;
		}
		U_LOG_W("Leia conversion: loaded NeurD %u.%u.%u from %s (%s; provider built against %u.%u.%u)",
		        (unsigned)NEURD_GET_VERSION_MAJOR(nd->version), (unsigned)NEURD_GET_VERSION_MINOR(nd->version),
		        (unsigned)NEURD_GET_VERSION_PATCH(nd->version), path.c_str(), where,
		        (unsigned)NEURD_GET_VERSION_MAJOR(NEURD_VERSION), (unsigned)NEURD_GET_VERSION_MINOR(NEURD_VERSION),
		        (unsigned)NEURD_GET_VERSION_PATCH(NEURD_VERSION));
		snprintf(g.version, sizeof(g.version), "%u.%u.%u", (unsigned)NEURD_GET_VERSION_MAJOR(nd->version),
		         (unsigned)NEURD_GET_VERSION_MINOR(nd->version), (unsigned)NEURD_GET_VERSION_PATCH(nd->version));
		g_table_bytes = neurd_table_size(lib, nd, &g_table_src);
		if (g_table_bytes != 0) {
			U_LOG_W("Leia conversion: NeurD function table %zu bytes (%s; this provider's header: %zu)",
			        g_table_bytes, g_table_src, sizeof(struct NeurD));
		} else {
			U_LOG_W("Leia conversion: NeurD function table size unknown (no NeurD_get_table_size, no sized table "
			        "symbol): entries introduced in %s itself are not trusted",
			        g.version);
		}
		if (nd->version < g.k.min_version) {
			set_failed(LEIA_LIFT_MODULE_TOO_OLD, false,
			           "The Leia conversion runtime %s is older than the minimum %u.%u.%u", g.version,
			           (unsigned)NEURD_GET_VERSION_MAJOR(g.k.min_version),
			           (unsigned)NEURD_GET_VERSION_MINOR(g.k.min_version),
			           (unsigned)NEURD_GET_VERSION_PATCH(g.k.min_version));
			U_LOG_W("Leia conversion: %s", g.detail);
			return g.module_status;
		}
		if (NEURD_GET_VERSION_MAJOR(nd->version) != 0 || !LEIA_NEURD_HAS(nd, create_stream) ||
		    !LEIA_NEURD_HAS(nd, convert_stream_cpu) || !LEIA_NEURD_HAS(nd, set_prop_1i) ||
		    !LEIA_NEURD_HAS(nd, set_prop_1f)) {
			set_failed(LEIA_LIFT_MODULE_TOO_OLD, false, "The Leia conversion runtime %s lacks the CPU stream API",
			           g.version);
			U_LOG_W("Leia conversion: %s", g.detail);
			return g.module_status;
		}
		if (LEIA_NEURD_HAS(nd, set_logger_callback)) {
			NeurD_set_logger_callback(nd, neurd_log_cb);
		}
		g.nd = nd;
		g.loaded_path = load_path;
	}

	struct NeurD const *nd = g.nd;
	// Process-wide defaults that NeurD reads at init.
	NeurD_set_prop_1i(nd, NEURD_PROP_OUTPUT_TYPE, NEURD_OUTPUT_IMAGE_TYPE_SBS);
	NeurD_set_prop_1i(nd, NEURD_PROP_INPUT_AUTOSCALING, g.k.autoscaling);
	NeurD_set_prop_1i(nd, NEURD_PROP_INPAINT_TYPE, NEURD_INPAINT_TYPE_V1_STRETCH);
	if (g.k.backend != kBackendAuto && LEIA_NEURD_HAS(nd, set_backend)) {
		const enum NeurD_status bs = NeurD_set_backend(nd, (enum NeurD_backend)g.k.backend);
		if (bs != NEURD_SUCCESS) {
			U_LOG_W("Leia conversion: NeurD_set_backend(%s) -> %s", backend_str((enum NeurD_backend)g.k.backend),
			        status_str(bs));
		}
	}

	// The licence activation (licensed builds) can need the network: ACTIVATING
	// (network_retry) is reported until a later warm succeeds.
	g.module_status = LEIA_LIFT_MODULE_ACTIVATING;
	const uint64_t t0 = now_ms();
	enum NeurD_status st;
	if (LEIA_NEURD_HAS(nd, init_with_options)) {
		struct NeurD_init_options opts = {};
		opts.struct_size = (uint32_t)sizeof(opts);
		// 0: NEURD_MODEL_PHOTO_RELATIVE_QUALITY, which NeurD < 0.5.1 requires here.
		// 0.5.1 removed the photo model and the name (the field is unused).
		opts.photo_model_id = 0;
		opts.video_model_id = g.k.video_model;
		st = NeurD_init_with_options(nd, NEURD_TRUE, &opts);
	} else if (LEIA_NEURD_HAS(nd, init)) {
		st = NeurD_init(nd, NEURD_TRUE);
	} else {
		st = NEURD_UNAVAILABLE_OUTDATED_RUNTIME;
	}
	if (st == NEURD_LICENSE_NETWORK_ERROR || st == NEURD_NETWORK_ERROR) {
		g.network_retry = true;
		g.next_retry_ms = now_ms() + kActivationRetryMs;
		snprintf(g.detail, sizeof(g.detail), "Leia conversion runtime licence activation needs the network");
		U_LOG_W("Leia conversion: NeurD licence activation needs the network (%s) — retry in %llus",
		        status_str(st), (unsigned long long)(kActivationRetryMs / 1000));
		return g.module_status;
	}
	if (st != NEURD_SUCCESS) {
		if (st == NEURD_INVALID_LICENSE) {
			set_failed(LEIA_LIFT_MODULE_UNLICENSED, false, "Leia conversion runtime licence refused (INVALID_LICENSE)");
		} else {
			set_failed(LEIA_LIFT_MODULE_LOAD_FAILED, false, "Leia conversion runtime init failed: %s", status_str(st));
		}
		U_LOG_W("Leia conversion: %s", g.detail);
		return g.module_status;
	}
	enum NeurD_backend be = g.k.backend == kBackendAuto ? NEURD_BACKEND_OPENVINO : (enum NeurD_backend)g.k.backend;
	if (LEIA_NEURD_HAS(nd, get_backend)) {
		NeurD_get_backend(nd, &be);
	}
	snprintf(g.backend, sizeof(g.backend), "leia-%s", backend_str(be));
	g.stream_props = nd->version >= kStreamPropsVersion && LEIA_NEURD_HAS(nd, set_stream_prop_1f) &&
	                 LEIA_NEURD_HAS(nd, set_stream_prop_1i);
#ifdef DXR_LEIA_NEURD_HAS_CPU_EX
	g.cpu_ex = LEIA_NEURD_HAS(nd, convert_stream_cpu_ex);
#else
	g.cpu_ex = false;
#endif
	g.offaxis_ok = true;
	g.vk = false;
	g.vk_depth = false;
#ifdef DXR_LEIA_NEURD_HAS_VK
	if (g.cpu_ex && LEIA_NEURD_HAS(nd, get_vk_caps) && LEIA_NEURD_HAS(nd, import_vk_image) &&
	    LEIA_NEURD_HAS(nd, release_vk_image) && LEIA_NEURD_HAS(nd, convert_stream_vk_ex)) {
		struct NeurD_vk_caps vc = {};
		vc.struct_size = (uint32_t)sizeof(vc);
		if (NeurD_get_vk_caps(nd, &vc) == NEURD_SUCCESS) {
			g.vk = (vc.handle_types & (1u << NEURD_VK_HANDLE_OPAQUE_FD)) != 0 &&
			       (vc.input_pix_fmts & (1u << NEURD_PIXEL_FORMAT_RGBA8)) != 0 &&
			       (vc.views_pix_fmts & (1u << NEURD_PIXEL_FORMAT_RGBA8)) != 0;
#ifdef DXR_LEIA_NEURD_HAS_VK_DEPTH
			// A NeurD older than the header leaves the member it does not know at 0.
			g.vk_depth = g.vk && (vc.depth_pix_fmts & (1u << NEURD_PIXEL_FORMAT_R32F)) != 0;
#endif
		}
		U_LOG_W("Leia conversion: NeurD GPU interop (_vk): %s%s (handle types 0x%x, input fmts 0x%x, views fmts "
		        "0x%x)",
		        g.vk ? "OPAQUE_FD RGBA8 -> the runtime's GPU lane" : "not usable on this backend",
		        g.vk ? (g.vk_depth ? ", float depth on it" : ", no float depth on it") : "", vc.handle_types,
		        vc.input_pix_fmts, vc.views_pix_fmts);
	}
#endif
	g.mtl = false;
#ifdef DXR_LEIA_NEURD_HAS_MTL
	if (g.cpu_ex && LEIA_NEURD_HAS(nd, get_mtl_caps) && LEIA_NEURD_HAS(nd, import_mtl_image) &&
	    LEIA_NEURD_HAS(nd, release_mtl_image) && LEIA_NEURD_HAS(nd, convert_stream_mtl_ex)) {
		struct NeurD_mtl_caps mc = {};
		mc.struct_size = (uint32_t)sizeof(mc);
		const uint32_t rgba = (1u << NEURD_PIXEL_FORMAT_RGBA8) | (1u << NEURD_PIXEL_FORMAT_BGRA8);
		if (NeurD_get_mtl_caps(nd, &mc) == NEURD_SUCCESS) {
			g.mtl = (mc.handle_types & (1u << NEURD_MTL_HANDLE_IOSURFACE)) != 0 &&
			        (mc.input_pix_fmts & rgba) == rgba && (mc.views_pix_fmts & rgba) == rgba;
		}
		U_LOG_W("Leia conversion: NeurD GPU interop (_mtl): %s (handle types 0x%x, input fmts 0x%x, views fmts "
		        "0x%x)",
		        g.mtl ? "IOSurface RGBA8 / BGRA8 -> the runtime's GPU lane (depth on the host)"
		              : "not usable on this backend",
		        mc.handle_types, mc.input_pix_fmts, mc.views_pix_fmts);
	}
#endif
	// Float depth on the CPU lane (cpu_ex): OpenVINO and CoreML (macOS, NeurD >= 0.5.2) read their
	// raw output back; CUDA reads its converter's back from NeurD 0.5.2 (media_sdk#684), the release
	// that also brought depth on the GPU lane, which therefore marks it. Depth is advertised only
	// where every lane offered delivers it (views_vk).
	g.float_depth = g.cpu_ex && (be == NEURD_BACKEND_OPENVINO || (int)be == kBackendCoreML ||
	                             (be == NEURD_BACKEND_CUDA && g.vk_depth));
	g.module_status = LEIA_LIFT_MODULE_READY;
	g.network_retry = false;
	g.recheckable = false;
	g.p_valid = false;
	g.plane_log_period_s = -1; // re-read: `conv set ... TimingLog` + re-warm takes effect
	snprintf(g.detail, sizeof(g.detail), "Leia conversion runtime %s ready (%s, CPU transport)", g.version,
	         g.backend);
	U_LOG_W("Leia conversion: NeurD READY in %llu ms — backend %s, per-stream props %s, depth_gain=%.2f "
	        "dilate=%d conv_gain=%.2f scale=%d view_gain=%.2f y_gain=%.2f offaxis=%d relief_m=%.3f [CPU transport: %s]",
	        (unsigned long long)(now_ms() - t0), g.backend, g.stream_props ? "yes" : "no (NeurD < 0.4.9)",
	        (double)g.k.depth_gain, (int)g.k.dilate, (double)g.k.conv_gain, (int)g.k.autoscaling,
	        (double)g.k.view_gain, (double)g.k.y_gain, g.k.offaxis ? 1 : 0, (double)g.k.relief_m,
	        g.cpu_ex ? (g.float_depth ? "convert_stream_cpu_ex, look-around + float depth"
	                                  : "convert_stream_cpu_ex, look-around, no float depth on this backend")
	                 : "views only, no look-around (NeurD < 0.5.0, its table lacks cpu_ex, or provider built without cpu_ex)");
	return g.module_status;
}

extern "C" void
leia_lift_neurd_get_status(struct leia_lift_neurd *lift, struct leia_lift_neurd_status *out)
{
	(void)lift;
	if (out == nullptr) {
		return;
	}
	*out = {};
	std::lock_guard<std::mutex> lock(g.mtx);
	out->module_status = g.module_status;
	out->network_retry = g.network_retry;
	out->recheckable = g.recheckable;
	snprintf(out->version, sizeof(out->version), "%s", g.version);
	snprintf(out->detail, sizeof(out->detail), "%s", g.detail);
	{
		std::lock_guard<std::mutex> ll(g_licence_mtx);
		snprintf(out->licence, sizeof(out->licence), "%s", g_licence);
	}
	if (g.module_status == LEIA_LIFT_MODULE_READY) {
		snprintf(out->backend, sizeof(out->backend), "%s", g.backend);
	}
	// NeurD_convert_stream_cpu_ex: the Windows module's contract (float depth
	// on OpenVINO, the off-axis camera, NeurD owns AUTO). The plain CPU convert
	// returns views only and the runtime keeps AUTO.
	const bool ready = g.module_status == LEIA_LIFT_MODULE_READY;
	// Float depth on either lane: the CPU lane's (OpenVINO) or the GPU lane's.
	out->float_depth = ready && (g.float_depth || g.vk_depth);
	out->vk_depth = ready && g.vk_depth;
	out->metric_depth = out->float_depth && g.k.video_model == NEURD_MODEL_VIDEO_METRIC_QUALITY;
	out->offaxis = ready && g.cpu_ex && g.k.offaxis && g.offaxis_ok;
	out->own_autoconv = ready && g.cpu_ex;
	out->latency_ns = g.latency_ns;
	out->nd_luid = 0;
	out->vk_interop = ready && g.vk;
	out->mtl_interop = ready && g.mtl;
}

extern "C" bool
leia_lift_neurd_stream_create(struct leia_lift_neurd *lift,
                              const struct leia_lift_neurd_stream_desc *desc,
                              uint64_t *out_id)
{
	if (lift == nullptr || desc == nullptr || out_id == nullptr || desc->mode != LEIA_LIFT_MODE_SBS) {
		return false; // the CPU path synthesises two views; no depth / N-view output
	}
	std::lock_guard<std::mutex> lock(g.mtx);
	if (g.module_status != LEIA_LIFT_MODULE_READY || g.nd == nullptr) {
		return false;
	}
	struct NeurD_stream *ns = nullptr;
	const enum NeurD_status st = NeurD_create_stream(g.nd, &ns);
	if (st != NEURD_SUCCESS || ns == nullptr) {
		LIFT_WARN_ONCE("Leia conversion: NeurD_create_stream -> %s", status_str(st));
		return false;
	}
	lift_stream s = {};
	s.id = ++lift->next_id;
	s.mode = desc->mode;
	s.ns = ns;
	s.sp_inpaint = s.sp_autoconv = s.sp_dilate = -1;
	s.sp_pipeline = -1;
	s.sp_gain = s.sp_conv = NAN;
	s.aux_depth = (desc->aux_outputs & LEIA_LIFT_AUX_DEPTH) != 0;
	// As the Windows module: the float depth of each convert when the runtime asked
	// for it, or when the metric off-axis camera needs the model's scale.
	const bool metric_oa = g.k.video_model == NEURD_MODEL_VIDEO_METRIC_QUALITY && g.cpu_ex && g.k.offaxis;
	if ((g.float_depth || g.vk_depth) && (s.aux_depth || metric_oa)) {
		s.retain = true;
		U_LOG_W("Leia conversion: stream %llu float depth per convert (%s%s%s, %s)", (unsigned long long)s.id,
		        g.float_depth ? "convert_stream_cpu_ex" : "", g.float_depth && g.vk_depth ? " / " : "",
		        g.vk_depth ? "convert_stream_vk_ex" : "", s.aux_depth ? "aux depth requested" : "metric off-axis scale");
	} else if (s.aux_depth) {
		LIFT_WARN_ONCE("Leia conversion: aux depth requested but NeurD has no float depth here (needs >= 0.5.0 "
		               "convert_stream_cpu_ex on OpenVINO, or >= 0.5.2 convert_stream_vk_ex) — none will be returned");
	}
	lift->streams.push_back(s);
	*out_id = s.id;
	return true;
}

extern "C" void
leia_lift_neurd_stream_destroy(struct leia_lift_neurd *lift, uint64_t id)
{
	if (lift == nullptr) {
		return;
	}
	for (auto it = lift->streams.begin(); it != lift->streams.end(); ++it) {
		if (it->id == id) {
			std::lock_guard<std::mutex> lock(g.mtx);
			if (g.nd != nullptr && it->ns != nullptr) {
				NeurD_destroy_stream(g.nd, it->ns);
			}
			lift->streams.erase(it);
#ifdef DXR_LEIA_NEURD_HAS_VK
			if (lift->streams.empty()) {
				vk_release_all_locked(); // the runtime frees its images with its streams
			} else {
				// Its imports pin allocations the runtime freed with the stream: back to the
				// cap of the streams left (least recently used out first).
				vk_trim_locked(lift->streams.size() * kVkImportsPerStream);
			}
#endif
#ifdef DXR_LEIA_NEURD_HAS_MTL
			if (lift->streams.empty()) {
				mtl_release_all_locked();
			} else {
				mtl_trim_locked(lift->streams.size() * kMtlImportsPerStream);
			}
#endif
			return;
		}
	}
}

extern "C" void
leia_lift_neurd_stream_reset(struct leia_lift_neurd *lift, uint64_t id)
{
	// NeurD's CPU path keeps no temporal state per stream: nothing to reset.
	(void)lift;
	(void)id;
}

namespace {

bool
prop_i(enum NeurD_prop p, int32_t v, int32_t &last)
{
	if (g.p_valid && last == v) {
		return true;
	}
	const enum NeurD_status st = NeurD_set_prop_1i(g.nd, p, v);
	if (st != NEURD_SUCCESS) {
		LIFT_WARN_ONCE("Leia conversion: NeurD_set_prop_1i(%d, %d) -> %s", (int)p, (int)v, status_str(st));
		return false;
	}
	last = v;
	return true;
}

bool
prop_f(enum NeurD_prop p, float v, float &last)
{
	if (g.p_valid && last == v) {
		return true;
	}
	const enum NeurD_status st = NeurD_set_prop_1f(g.nd, p, v);
	if (st != NEURD_SUCCESS) {
		LIFT_WARN_ONCE("Leia conversion: NeurD_set_prop_1f(%d, %.3f) -> %s", (int)p, (double)v, status_str(st));
		return false;
	}
	last = v;
	return true;
}

bool
sprop_i(lift_stream &s, enum NeurD_prop p, int32_t v, int32_t &last)
{
	if (last == v) {
		return true;
	}
	const enum NeurD_status st = NeurD_set_stream_prop_1i(g.nd, s.ns, p, v);
	if (st != NEURD_SUCCESS) {
		LIFT_WARN_ONCE("Leia conversion: NeurD_set_stream_prop_1i(%d, %d) -> %s", (int)p, (int)v,
		               status_str(st));
		return false;
	}
	last = v;
	return true;
}

bool
sprop_f(lift_stream &s, enum NeurD_prop p, float v, float &last)
{
	if (last == v) {
		return true;
	}
	const enum NeurD_status st = NeurD_set_stream_prop_1f(g.nd, s.ns, p, v);
	if (st != NEURD_SUCCESS) {
		LIFT_WARN_ONCE("Leia conversion: NeurD_set_stream_prop_1f(%d, %.3f) -> %s", (int)p, (double)v,
		               status_str(st));
		return false;
	}
	last = v;
	return true;
}

} // namespace

namespace {

//! One WARN per camera-path change of a stream (lifecycle, never per frame), as
//! the Windows module's log_camera.
void
log_camera(lift_stream *s,
           const struct leia_lift_neurd_params &dp,
           bool use_oa,
           bool runtime_vp,
           bool dimless,
           const struct leia_lift_oa_screen &sc,
           const char *api)
{
	const uint32_t src_bits = dp.has_app_rig ? (dp.viewpoint_source & 7u) : 0u;
	const uint32_t key = (use_oa ? 1u : 0u) | (dimless ? 2u : 0u) | (src_bits << 2) |
	                     ((s->metric_scale > 0.0f ? 1u : 0u) << 5) | (runtime_vp ? 1u << 6 : 0u);
	if (s->cam_logged == key) {
		return;
	}
	s->cam_logged = key;
	if (use_oa) {
		const bool rig = dp.has_app_rig && (dp.viewpoint_source == LEIA_LIFT_VIEWPOINTS_DISPLAY_RIG ||
		                                    dp.viewpoint_source == LEIA_LIFT_VIEWPOINTS_CAMERA_RIG);
		U_LOG_W(
		    "Leia conversion: stream %llu camera = OFF-AXIS (screen %.0fx%.0f mm, relief %.0f mm %s, screen %.0f mm "
		    "behind the nearest relief plane, nominal eye %.0f mm; viewpoints %s%s) [%s]",
		    (unsigned long long)s->id, (double)(sc.screen_width_m * 1000.0f),
		    (double)(sc.screen_height_m * 1000.0f), (double)(sc.depth_scale_m * 1000.0f),
		    s->metric_scale > 0.0f ? "metric (MetricReliefMaxM cap)" : "relative (ReliefDepthM)",
		    (double)(sc.convergence_depth_m * 1000.0f), (double)(sc.nominal_eye_z_m * 1000.0f),
		    rig ? "= the app's rig, as given" : "tracked/explicit x ViewGain/YGain",
		    runtime_vp ? "" : " — none passed: default pair at the nominal distance", api);
		return;
	}
	U_LOG_W("Leia conversion: stream %llu camera = %s [%s] (%s)", (unsigned long long)s->id,
	        dimless ? "LEGACY dimensionless" : "FIXED pair, no look-around", dimless ? api : "convert_stream_cpu",
	        !g.cpu_ex        ? "NeurD has no convert_stream_cpu_ex (< 0.5.0, or not in its function table)"
	        : !g.k.offaxis   ? "OffAxis=0"
	        : !g.offaxis_ok  ? "NeurD has no GL view renderer in this process"
	                         : "the runtime passed no rect-relative viewpoint policy / rect size");
}

//! TimingLog setting (seconds between diagnostic lines; 0 = off), read once per activation,
//! as the plugin's own timing lines read it.
int64_t
plane_log_period_s()
{
	if (g.plane_log_period_s < 0) {
		g.plane_log_period_s = 0;
		char v[16] = {};
		if (setting_lookup("TimingLog", v, sizeof(v))) {
			char *end = nullptr;
			const long n = strtol(v, &end, 10);
			if (end != v && n >= 0 && n <= 3600) {
				g.plane_log_period_s = n;
			}
		}
	}
	return g.plane_log_period_s;
}

/*!
 * TimingLog diagnostics of the off-axis camera: every TimingLog seconds, one line
 * per stream with where the screen plane sat (mm behind the nearest relief plane:
 * min / mean / max over the window) and the convergence NeurD reported for the
 * frames (it anchors the AUTO plane). A plane that moves over the window is
 * auto-convergence at work; a fixed one is a fixed convergence.
 */
void
plane_record(lift_stream *s, bool auto_conv, const struct leia_lift_oa_screen &sc, float nd_convergence)
{
	const int64_t period = plane_log_period_s();
	if (period == 0) {
		return;
	}
	const float c_mm = sc.convergence_depth_m * 1000.0f;
	const uint64_t now = now_ns();
	if (s->plane_n == 0) {
		s->plane_window_ns = now;
		s->plane_min_mm = s->plane_max_mm = c_mm;
		s->plane_sum_mm = 0.0;
		s->nd_conv_n = 0;
	}
	s->plane_n++;
	s->plane_sum_mm += c_mm;
	s->plane_min_mm = std::min(s->plane_min_mm, c_mm);
	s->plane_max_mm = std::max(s->plane_max_mm, c_mm);
	if (std::isfinite(nd_convergence)) { // NAN: NeurD could not say for that frame
		s->nd_conv_min = s->nd_conv_n == 0 ? nd_convergence : std::min(s->nd_conv_min, nd_convergence);
		s->nd_conv_max = s->nd_conv_n == 0 ? nd_convergence : std::max(s->nd_conv_max, nd_convergence);
		s->nd_conv_n++;
	}
	s->plane_relief_mm = sc.depth_scale_m * 1000.0f;
	s->plane_auto = auto_conv;
	if (now - s->plane_window_ns < (uint64_t)period * 1000000000ull) {
		return;
	}
	char conv[48] = "n/a: NeurD did not say";
	if (s->nd_conv_n > 0) {
		snprintf(conv, sizeof(conv), "%.4f..%.4f", (double)s->nd_conv_min, (double)s->nd_conv_max);
	}
	U_LOG_W("Leia conversion: stream %llu off-axis plane %.1f mm behind the nearest relief plane (min %.1f, "
	        "max %.1f; relief %.0f mm) over %u frames; NeurD convergence %s (%s)",
	        (unsigned long long)s->id, s->plane_sum_mm / (double)s->plane_n, (double)s->plane_min_mm,
	        (double)s->plane_max_mm, (double)s->plane_relief_mm, s->plane_n, conv,
	        s->plane_auto ? "AUTO: the plane follows it" : "fixed by the app");
	s->plane_n = 0;
}

/*!
 * The off-axis AUTO anchor of a convert that brought no depth (the GPU lane never asks for it,
 * the CPU lane only for aux depth or the metric scale): NeurD's convergence for the stream, read
 * back after the convert, as the Windows module does. While NEURD_PROP_AUTO_CONVERGENCE is on it
 * is NeurD's auto-convergence of that inference (kept per stream, since this module sets the
 * stream's NEURD_PROP_CONVERGENCE), and it anchors the next frame's screen plane. When NeurD
 * can't say, the anchor stays as it was (mid-depth until NeurD has said once).
 *
 * Without per-stream properties (NeurD < 0.4.9) the read falls back to the process-wide property,
 * which NeurD's auto-convergence of the LAST convert wrote: with several streams, each stream's
 * plane then follows whichever converted last.
 *
 * Returns the convergence NeurD rendered with, for the TimingLog line: under a fixed convergence,
 * the one this module set (@p nd_conv); NAN when NeurD can't say.
 */
float
anchor_from_nd_convergence(lift_stream *s, bool auto_conv, float nd_conv)
{
	if (!auto_conv) {
		s->auto_zero_h = 0.0f;
		return nd_conv;
	}
	float c = 0.0f;
	enum NeurD_status st = NEURD_UNAVAILABLE_OUTDATED_RUNTIME;
	if (g.stream_props && !s->sp_off && LEIA_NEURD_HAS(g.nd, get_stream_prop_1f)) {
		st = NeurD_get_stream_prop_1f(g.nd, s->ns, NEURD_PROP_CONVERGENCE, &c);
	}
	if (st != NEURD_SUCCESS && LEIA_NEURD_HAS(g.nd, get_prop_1f)) {
		st = NeurD_get_prop_1f(g.nd, NEURD_PROP_CONVERGENCE, &c);
	}
	if (st != NEURD_SUCCESS || !std::isfinite(c)) {
		return NAN; // the anchor stays as it was
	}
	s->auto_zero_h = leia_lift_nd_legacy_zero_h(c); // clamped to [1e-3, 1]: always "known"
	return c;
}

} // namespace

namespace {

/*!
 * The one convert: host BGR8 (@p in -> @p out) or, with @p vin, GPU RGBA8
 * (@p vin -> @p vviews through NeurD_convert_stream_vk_ex; with @p vdepth, the
 * float depth of the same inference resampled into that R32F target, and
 * *@p depth_written says whether it was). Parameters, props and camera are built
 * once for both.
 */
bool
convert_impl(struct leia_lift_neurd *lift,
             uint64_t id,
             const struct leia_conv_bgr8_image *in,
             const struct leia_conv_vk_image *vin,
             const struct leia_conv_vk_image *vviews,
             const struct leia_conv_vk_image *vdepth,
             bool *depth_written,
             const struct leia_conv_mtl_image *min,
             const struct leia_conv_mtl_image *mviews,
             const struct leia_lift_neurd_params *params,
             const float *viewpoints_m,
             uint32_t viewpoint_floats,
             struct leia_conv_bgr8_image *out)
{
	const bool vk = vin != nullptr;
	const bool mtl = min != nullptr; //!< the macOS GPU lane (NeurD_convert_stream_mtl_ex)
	if (depth_written != nullptr) {
		*depth_written = false;
	}
	// A depth target's rows must fit its allocation too; one that does not is ignored.
	if (vdepth != nullptr && (vdepth->fd < 0 || vdepth->width == 0 || vdepth->height == 0 ||
	                          (uint64_t)vdepth->stride < (uint64_t)vdepth->width * 4u ||
	                          (uint64_t)vdepth->stride * vdepth->height > vdepth->allocation_size)) {
		vdepth = nullptr;
	}
	if (vk) {
		// 64-bit: no width can wrap the comparisons. Rows must fit the allocation.
		if (lift == nullptr || params == nullptr || vviews == nullptr || vin->fd < 0 || vviews->fd < 0 ||
		    vin->width == 0 || vin->height == 0 || (uint64_t)vin->stride < (uint64_t)vin->width * 4u ||
		    (uint64_t)vviews->width < (uint64_t)vin->width * 2u || vviews->height < vin->height ||
		    (uint64_t)vviews->stride < (uint64_t)vviews->width * 4u ||
		    (uint64_t)vin->stride * vin->height > vin->allocation_size ||
		    (uint64_t)vviews->stride * vviews->height > vviews->allocation_size) {
			return false;
		}
	} else if (mtl) {
		if (lift == nullptr || params == nullptr || mviews == nullptr || min->surface == nullptr ||
		    mviews->surface == nullptr || min->width == 0 || min->height == 0 ||
		    (uint64_t)mviews->width < (uint64_t)min->width * 2u || mviews->height < min->height) {
			return false;
		}
	} else {
		if (lift == nullptr || in == nullptr || in->data == nullptr || params == nullptr || out == nullptr ||
		    in->width == 0 || in->height == 0 || in->stride != in->width * 3u) {
			return false; // NeurD's plain CPU convert reads a tight BGR8 array (it ignores the stride)
		}
		*out = {};
	}
	const uint32_t in_w = vk ? vin->width : mtl ? min->width : in->width;
	const uint32_t in_h = vk ? vin->height : mtl ? min->height : in->height;
	lift_stream *s = nullptr;
	for (auto &it : lift->streams) {
		if (it.id == id) {
			s = &it;
		}
	}
	if (s == nullptr) {
		return false;
	}
	s->depth_valid = false;
	std::lock_guard<std::mutex> lock(g.mtx);
	if (g.module_status != LEIA_LIFT_MODULE_READY || g.nd == nullptr || (vk && !g.vk) || (mtl && !g.mtl)) {
		return false;
	}
	struct NeurD const *nd = g.nd;
	constexpr uint32_t views = 2;

	// ---- Parameters, exactly as the Windows module maps them.
	struct leia_lift_neurd_params dp = *params;
	if (dp.convergence_metric_m > 0.0f) {
		// The plane as a metric depth (the units of the metric aux depth this stream
		// returned): h0 = S / (255 d) is the 8-bit disparity NeurD puts at zero
		// parallax. No scale yet (first frames) = AUTO.
		if (s->metric_scale > 0.0f) {
			const float h0 = leia_lift_h_from_metric_depth(s->metric_scale, dp.convergence_metric_m);
			dp.convergence = h0 > 0.0f ? clampf(1.0f - h0, 0.0f, 1.0f) : -1.0f;
		} else {
			dp.convergence = -1.0f;
		}
	}
	const bool auto_conv = !(dp.convergence >= 0.0f);
	const float nd_conv = clampf(g.k.conv_gain * (clampf(dp.convergence, 0.0f, 1.0f) - 0.5f), -0.2f, 0.2f);
	float strength = dp.strength >= 0.0f && std::isfinite(dp.strength) ? dp.strength : 1.0f;
	const int32_t inpaint = dp.inpaint != 0 ? NEURD_INPAINT_TYPE_V1_BLUR : NEURD_INPAINT_TYPE_V1_STRETCH;

	// ---- Viewpoints (the Windows module's step 4): the runtime's, else none.
	const bool runtime_vp = viewpoints_m != nullptr && viewpoint_floats >= 3;
	std::vector<float> src_m; // metres, (x,y,z) per view
	if (runtime_vp && viewpoint_floats % 3 == 0 && viewpoint_floats / 3 == views) {
		src_m.assign(viewpoints_m, viewpoints_m + viewpoint_floats);
	}
	std::vector<float> vp; // dimensionless NeurD pattern, one triplet per view
	struct leia_lift_vp_policy pol = {};
	pol.active = dp.has_policy && runtime_vp;
	pol.baseline_m = dp.baseline_m;
	pol.axis_mode = dp.axis_mode;
	pol.max_offset_m = dp.max_offset_m;
	pol.ref_z_m = dp.ref_z_m;
	if (!src_m.empty()) {
		const struct leia_lift_vp_gains gains = {g.k.view_gain, g.k.y_gain, g.k.z_gain};
		for (uint32_t i = 0; i < views; i++) {
			float n[3];
			leia_lift_vp_map(&pol, &gains, &src_m[i * 3], n);
			vp.insert(vp.end(), n, n + 3);
		}
	}
	const uint32_t vp_key = pol.active ? (1u | (dp.axis_mode << 1)) : 0u;
	if (!vp.empty() && s->vp_logged != vp_key) {
		s->vp_logged = vp_key;
		U_LOG_W("Leia conversion: stream %llu viewpoints = %s (frame %s, axis %u, baseline %.1f mm, rect %.0fx%.0f "
		        "mm, ref z %.0f mm) view_gain=%.2f y_gain=%.2f",
		        (unsigned long long)s->id, pol.active ? "runtime policy" : "legacy mapping",
		        dp.viewpoint_frame == 1u ? "rect" : "panel", (unsigned)dp.axis_mode,
		        (double)(dp.baseline_m * 1000.0f), (double)(dp.rect_width_m * 1000.0f),
		        (double)(dp.rect_height_m * 1000.0f), (double)(dp.ref_z_m * 1000.0f), (double)g.k.view_gain,
		        (double)g.k.y_gain);
	}

	// ---- Metric off-axis camera (the Windows module's step 4b, same helper).
	bool use_oa = false;
	float oa_zero_h = -1.0f;
	struct leia_lift_oa_screen sc = {};
	std::vector<float> oa_eyes;
	if ((g.cpu_ex || vk) && g.offaxis_ok && g.k.offaxis && dp.has_policy && dp.viewpoint_frame == 1u &&
	    dp.rect_width_m > 0.0f && dp.rect_height_m > 0.0f) {
		struct leia_lift_oa_in oi = {};
		oi.rect_width_m = dp.rect_width_m;
		oi.rect_height_m = dp.rect_height_m;
		oi.nominal_z_m = (dp.has_app_rig && dp.nominal_z_m > 0.0f) ? dp.nominal_z_m : dp.ref_z_m;
		oi.viewpoint_source = dp.has_app_rig ? dp.viewpoint_source : LEIA_LIFT_VIEWPOINTS_TRACKED;
		oi.view_gain = g.k.view_gain;
		oi.y_gain = g.k.y_gain;
		oi.baseline_m = dp.baseline_m;
		oi.strength = dp.strength;
		oi.convergence = dp.convergence; // < 0 = auto
		oi.auto_zero_h = s->auto_zero_h;
		oi.metric = s->metric_scale > 0.0f;
		oi.inverse_depth_scale = s->metric_scale;
		oi.relief_m = g.k.relief_m;
		oi.metric_relief_max_m = g.k.metric_relief_max_m;
		const uint32_t n_in = (runtime_vp && !src_m.empty()) ? (uint32_t)(src_m.size() / 3) : 0u;
		oa_eyes.resize((size_t)std::max(n_in, 2u) * 3);
		uint32_t n_out = 0;
		if (leia_lift_oa_build(&oi, n_in > 0 ? src_m.data() : nullptr, n_in, &sc, oa_eyes.data(), &n_out,
		                       &oa_zero_h)) {
			oa_eyes.resize((size_t)n_out * 3);
			use_oa = true;
		}
	}
	// cpu_ex runs whenever it has something the plain convert cannot do; the
	// GPU path is _ex only.
	const bool use_ex = vk || mtl || (g.cpu_ex && (use_oa || !vp.empty() || s->retain));

	if (!use_ex) {
		// Plain CPU convert: NeurD's fixed pair is x = ±0.5, one unit = the nominal
		// 63 mm baseline; its disparity scales with the gain, so the pair's
		// horizontal separation is honoured as a gain factor (no look-around).
		float sep = 0.0f;
		if (runtime_vp && viewpoint_floats >= 6) {
			sep = viewpoints_m[3] - viewpoints_m[0];
		} else if (dp.baseline_m > 0.0f) {
			sep = dp.baseline_m;
		}
		if (std::isfinite(sep) && sep > 0.0f) {
			strength *= std::min(sep / LEIA_LIFT_VP_REF_BASELINE_M, 10.0f);
		} else if (runtime_vp && viewpoint_floats >= 6 && std::isfinite(sep) && sep <= 0.0f) {
			strength = 0.0f; // coincident (or swapped) eyes: no parallax
		}
	}
	const float gain = clampf(strength * g.k.depth_gain, 0.0f, 10.0f);

	// OUTPUT_TYPE stays SBS (set before init; this arm never changes it).
	bool ok = prop_i(NEURD_PROP_INPUT_AUTOSCALING, g.k.autoscaling, g.p_autoscale);
	bool per_stream = false;
	if (ok && g.stream_props && !s->sp_off) {
		per_stream = sprop_i(*s, NEURD_PROP_INPAINT_TYPE, inpaint, s->sp_inpaint) &&
		             sprop_i(*s, NEURD_PROP_AUTO_CONVERGENCE, auto_conv ? 1 : 0, s->sp_autoconv) &&
		             sprop_f(*s, NEURD_PROP_GAIN_MULTIPLIER, gain, s->sp_gain) &&
		             sprop_i(*s, NEURD_PROP_DILATE_RADIO, g.k.dilate, s->sp_dilate);
		if (per_stream && (!auto_conv || !s->sp_conv_set)) {
			per_stream = sprop_f(*s, NEURD_PROP_CONVERGENCE, auto_conv ? 0.0f : nd_conv, s->sp_conv);
			s->sp_conv_set = per_stream;
		}
		if (!per_stream) {
			U_LOG_W("Leia conversion: stream %llu per-stream props refused — process-wide props from now on",
			        (unsigned long long)s->id);
			s->sp_off = true;
		}
	}
	if (ok && !per_stream) {
		ok = prop_i(NEURD_PROP_INPAINT_TYPE, inpaint, g.p_inpaint) &&
		     prop_i(NEURD_PROP_AUTO_CONVERGENCE, auto_conv ? 1 : 0, g.p_autoconv) &&
		     prop_f(NEURD_PROP_GAIN_MULTIPLIER, gain, g.p_gain) &&
		     prop_i(NEURD_PROP_DILATE_RADIO, g.k.dilate, g.p_dilate);
		if (ok && !auto_conv) {
			ok = prop_f(NEURD_PROP_CONVERGENCE, nd_conv, g.p_conv);
		}
	}
	g.p_valid = ok;
	if (!ok) {
		return false;
	}

	struct NeurD_image img = {};
	if (!vk && !mtl) {
		img.data = const_cast<uint8_t *>(in->data);
		img.width = (int32_t)in->width;
		img.height = (int32_t)in->height;
		img.stride = (int32_t)in->stride;
		img.pix_fmt = NEURD_PIXEL_FORMAT_BGR8;
	}
	struct NeurD_image res = {};
	const uint64_t t0 = now_ns();
	enum NeurD_status st = NEURD_GENERIC_ERROR;
	bool converted = false;
#ifdef DXR_LEIA_NEURD_HAS_CPU_EX
	struct NeurD_depth_info ex_info = {};
	const float *ex_depth = nullptr;
	bool ex_depth_ok = false;      //!< ex_info describes this convert's depth
	bool vk_depth_written = false; //!< ...and NeurD resampled it into vdepth
	struct NeurD_screen_desc oa_screen = {};
	if (use_ex) {
		static const float kDefaultPair[6] = {-0.5f, 0.0f, 0.0f, 0.5f, 0.0f, 0.0f};
		std::vector<struct NeurD_view_frustum> oa_views;
		struct NeurD_convert_params cp = {};
		cp.struct_size = (uint32_t)sizeof(cp);
		cp.output_pix_fmt = vk ? NEURD_PIXEL_FORMAT_RGBA8 : NEURD_PIXEL_FORMAT_BGR8;
		// The GPU lane returns depth from NeurD 0.5.2 (into the runtime's R32F target,
		// or only its description without one: the metric scale and the AUTO anchor).
		// Per lane: the GPU lane from NeurD 0.5.2 (into the runtime's R32F target, or only its
		// description without one: the metric scale and the AUTO anchor), unless a depth request
		// ever cost this stream a frame; the CPU lane where its backend reads depth back.
		cp.want_depth = (s->retain && (vk ? (g.vk_depth && !s->vk_depth_off) : g.float_depth)) ? NEURD_TRUE
		                                                                                      : NEURD_FALSE;
		if (use_oa) {
			oa_screen.struct_size = (uint32_t)sizeof(oa_screen);
			oa_screen.screen_width_m = sc.screen_width_m;
			oa_screen.screen_height_m = sc.screen_height_m;
			oa_screen.depth_scale_m = sc.depth_scale_m;
			oa_screen.convergence_depth_m = sc.convergence_depth_m;
			oa_screen.nominal_eye_z_m = sc.nominal_eye_z_m;
			oa_views.resize(oa_eyes.size() / 3);
			for (size_t i = 0; i < oa_views.size(); i++) {
				oa_views[i].eye_x_m = oa_eyes[i * 3 + 0];
				oa_views[i].eye_y_m = oa_eyes[i * 3 + 1];
				oa_views[i].eye_z_m = oa_eyes[i * 3 + 2];
			}
			cp.camera = NEURD_CAMERA_MODEL_OFFAXIS;
			cp.screen = &oa_screen;
			cp.views = oa_views.data();
			cp.view_count = (int32_t)oa_views.size();
		} else {
			cp.camera = NEURD_CAMERA_MODEL_DIMENSIONLESS;
			cp.viewpoint_pattern_xyz = vp.empty() ? kDefaultPair : vp.data();
			cp.viewpoint_pattern_size = vp.empty() ? 6 : (int32_t)vp.size();
		}
		ex_info.struct_size = (uint32_t)sizeof(ex_info);
		struct NeurD_convert_outputs co = {};
		co.struct_size = (uint32_t)sizeof(co);
		co.depth_info = &ex_info;
#ifdef DXR_LEIA_NEURD_HAS_MTL
		if (mtl) {
			// The views surface's own format (RGBA8 / BGRA8) is the output format.
			const size_t live = lift->streams.size();
			struct NeurD_mtl_image *ni = mtl_import_locked(min, NEURD_MTL_USAGE_INPUT, live, nullptr);
			int32_t views_fmt = 0;
			struct NeurD_mtl_image *nv =
			    ni != nullptr ? mtl_import_locked(mviews, NEURD_MTL_USAGE_VIEWS, live, &views_fmt) : nullptr;
			if (nv == nullptr) {
				return false; // logged by mtl_import_locked
			}
			cp.output_pix_fmt = (enum NeurD_pixel_format)views_fmt;
#ifdef DXR_LEIA_NEURD_HAS_PIPELINE
			// Pipeline: the model on the Neural Engine overlaps the render of the previous frame.
			// Its own stream prop, set apart from the others: a NeurD without it refuses only this.
			const int32_t want_pipe = g.k.pipeline ? 1 : 0;
			if (s->sp_pipeline != want_pipe && g.stream_props && LEIA_NEURD_HAS(nd, set_stream_prop_1i)) {
				const enum NeurD_status ps = NeurD_set_stream_prop_1i(nd, s->ns, NEURD_PROP_PIPELINE, want_pipe);
				s->sp_pipeline = want_pipe; // asked once either way
				if (ps == NEURD_SUCCESS) {
					U_LOG_W("Leia conversion: stream %llu pipelined %s (NEURD_PROP_PIPELINE; NeurD pipelines its first "
					        "stream only)",
					        (unsigned long long)s->id, want_pipe ? "ON: views one frame late" : "off");
				} else {
					LIFT_WARN_ONCE("Leia conversion: NEURD_PROP_PIPELINE -> %s: this NeurD does not pipeline",
					               status_str(ps));
				}
			}
#endif
			struct NeurD_mtl_targets tg = {};
			tg.struct_size = (uint32_t)sizeof(tg);
			tg.views = nv;
			st = NeurD_convert_stream_mtl_ex(nd, s->ns, ni, &tg, &cp, &co);
			if (st == NEURD_UNAVAILABLE_OUTDATED_RUNTIME && cp.want_depth && co.views.width > 0) {
				LIFT_WARN_ONCE("Leia conversion: NeurD returned no float depth on the IOSurface lane");
				st = NEURD_SUCCESS; // the views were written
			}
			if (st == NEURD_SUCCESS) {
				converted = true;
				ex_depth = static_cast<const float *>(co.depth.data); // host memory, as cpu_ex
				ex_depth_ok = ex_depth != nullptr;
			} else {
				if (use_oa && st == NEURD_UNAVAILABLE_OUTDATED_RUNTIME) {
					g.offaxis_ok = false;
				}
				LIFT_WARN_ONCE("Leia conversion: NeurD_convert_stream_mtl_ex (%ux%u -> %ux%u, %s) -> %s", in_w, in_h,
				               mviews->width, mviews->height, use_oa ? "off-axis" : "dimensionless",
				               status_str(st));
				return false;
			}
		} else
#endif
#ifdef DXR_LEIA_NEURD_HAS_VK
		if (vk) {
			const size_t live = lift->streams.size();
			struct NeurD_vk_image *ni = vk_import_locked(vin, NEURD_VK_USAGE_INPUT, live);
			struct NeurD_vk_image *nv =
			    ni != nullptr ? vk_import_locked(vviews, NEURD_VK_USAGE_VIEWS, live) : nullptr;
			if (nv == nullptr) {
				return false; // logged by vk_import_locked
			}
			struct NeurD_vk_targets tg = {};
			tg.struct_size = (uint32_t)sizeof(tg);
			tg.views = nv;
#ifdef DXR_LEIA_NEURD_HAS_VK_DEPTH
			if (cp.want_depth && vdepth != nullptr) {
				tg.depth = vk_import_locked(vdepth, NEURD_VK_USAGE_DEPTH, live); // NULL: logged, no texels
			}
#endif
			st = NeurD_convert_stream_vk_ex(nd, s->ns, ni, &tg, &cp, &co);
			if (st != NEURD_SUCCESS && cp.want_depth) {
				if (st == NEURD_UNAVAILABLE_OUTDATED_RUNTIME && co.views.width > 0) {
					// Views written, no depth path here (boosting / 360 input, or none): the
					// frame without depth. Without views it is the camera that failed: below.
					LIFT_WARN_ONCE("Leia conversion: NeurD returned no float depth on the GPU lane");
					st = NEURD_SUCCESS;
					cp.want_depth = NEURD_FALSE;
				} else if (st != NEURD_UNAVAILABLE_OUTDATED_RUNTIME) {
					// The depth request cost the frame (a NeurD before media_sdk#684 kept views
					// only on success): convert it again without depth, and stop asking on this
					// stream rather than freeze the video on a repeating failure.
					LIFT_WARN_ONCE("Leia conversion: NeurD_convert_stream_vk_ex with float depth -> %s: "
					               "converting without depth on this stream from now on",
					               status_str(st));
					s->vk_depth_off = true;
					cp.want_depth = NEURD_FALSE;
					tg.depth = nullptr;
					co = {};
					co.struct_size = (uint32_t)sizeof(co);
					co.depth_info = &ex_info;
					st = NeurD_convert_stream_vk_ex(nd, s->ns, ni, &tg, &cp, &co);
				}
			}
			if (st == NEURD_SUCCESS) {
				converted = true;
				// A frame whose depth failed keeps its views with outputs->depth empty.
				ex_depth_ok = cp.want_depth != NEURD_FALSE && co.depth.width > 0;
#ifdef DXR_LEIA_NEURD_HAS_VK_DEPTH
				vk_depth_written = ex_depth_ok && tg.depth != nullptr;
#endif
			} else {
				if (use_oa && st == NEURD_UNAVAILABLE_OUTDATED_RUNTIME) {
					g.offaxis_ok = false;
				}
				LIFT_WARN_ONCE("Leia conversion: NeurD_convert_stream_vk_ex (%ux%u -> %ux%u, %s) -> %s", in_w, in_h,
				               vviews->width, vviews->height, use_oa ? "off-axis" : "dimensionless",
				               status_str(st));
				return false;
			}
		} else
#endif
		    st = NeurD_convert_stream_cpu_ex(nd, s->ns, &img, &cp, &co);
		if (!vk && st == NEURD_UNAVAILABLE_OUTDATED_RUNTIME && co.views.data != nullptr) {
			LIFT_WARN_ONCE("Leia conversion: NeurD returned no float depth (backend without a host depth path)");
			st = NEURD_SUCCESS;
		}
		if (vk || mtl) {
			// written into the views target
		} else if (st == NEURD_SUCCESS && co.views.data != nullptr) {
			converted = true;
			res = co.views;
			ex_depth = static_cast<const float *>(co.depth.data);
			ex_depth_ok = ex_depth != nullptr;
		} else if (use_oa) {
			if (st == NEURD_UNAVAILABLE_OUTDATED_RUNTIME) {
				g.offaxis_ok = false; // no GL view renderer: never again in this process
			}
			LIFT_WARN_ONCE("Leia conversion: off-axis convert -> %s (screen %.3fx%.3f m, D %.3f, C %.3f, N %.3f) — "
			               "the fixed pair for that frame",
			               status_str(st), (double)sc.screen_width_m, (double)sc.screen_height_m,
			               (double)sc.depth_scale_m, (double)sc.convergence_depth_m, (double)sc.nominal_eye_z_m);
			use_oa = false;
		} else {
			LIFT_WARN_ONCE("Leia conversion: NeurD_convert_stream_cpu_ex -> %s — the fixed pair for that frame",
			               status_str(st));
		}
	}
#endif
	if ((vk || mtl) && !converted) {
		return false; // a build without the GPU path never gets here with vk / mtl
	}
	if (!converted) {
		st = NeurD_convert_stream_cpu(nd, s->ns, &img, NEURD_PIXEL_FORMAT_BGR8, &res);
	}
	const uint64_t dt = now_ns() - t0;
	if (!vk && !mtl &&
	    (st != NEURD_SUCCESS || res.data == nullptr || res.width <= 0 || res.height <= 0 || res.stride < res.width * 3)) {
		LIFT_WARN_ONCE("Leia conversion: NeurD CPU convert (%ux%u) -> %s", in_w, in_h, status_str(st));
		return false;
	}
	log_camera(s, dp, use_oa, runtime_vp, converted && !use_oa, sc,
	           vk ? "convert_stream_vk_ex" : mtl ? "convert_stream_mtl_ex" : "convert_stream_cpu_ex");

#ifdef DXR_LEIA_NEURD_HAS_CPU_EX
	// ---- Depth of the same inference (the Windows module's capture_depth_locked):
	// the metric scale, NeurD's own auto-convergence (the off-axis AUTO anchor),
	// and the aux depth when the runtime asked for it. On the GPU lane the texels
	// are already in the runtime's target (resampled by NeurD); depth_out then
	// describes them, with no host resource.
	if (converted && s->retain && ex_depth_ok) {
		s->metric_scale = (ex_info.units == NEURD_DEPTH_UNITS_METRIC_METERS) ? ex_info.inverse_depth_scale : 0.0f;
		s->auto_zero_h = auto_conv ? leia_lift_nd_legacy_zero_h(ex_info.convergence) : 0.0f;
		if (use_oa) {
			plane_record(s, auto_conv, sc, ex_info.convergence);
		}
		if (s->aux_depth && ex_info.width > 0 && ex_info.height > 0 && (!vk || vk_depth_written)) {
			struct leia_lift_nd_depth_info di = {};
			di.units = (ex_info.units == NEURD_DEPTH_UNITS_METRIC_METERS) ? LEIA_LIFT_DEPTH_UNITS_METRIC
			                                                              : LEIA_LIFT_DEPTH_UNITS_RELATIVE;
			di.width = ex_info.width;
			di.height = ex_info.height;
			di.source_width = ex_info.source_width;
			di.source_height = ex_info.source_height;
			di.focal_px_x = ex_info.focal_px_x;
			di.focal_px_y = ex_info.focal_px_y;
			di.principal_px_x = ex_info.principal_px_x;
			di.principal_px_y = ex_info.principal_px_y;
			di.near_m = ex_info.near_m;
			di.far_m = ex_info.far_m;
			di.inverse_depth_scale = ex_info.inverse_depth_scale;
			const float zero_h = use_oa ? oa_zero_h : leia_lift_nd_legacy_zero_h(ex_info.convergence);
			struct leia_lift_depth_meta m = {};
			leia_lift_depth_meta_from_info(&di, zero_h, &m);
			struct leia_lift_neurd_depth &o = s->depth_out;
			o = {};
			o.resource = const_cast<float *>(ex_depth); // host float32, row stride width * 4; NULL on the GPU lane
			o.format = 0;
			o.width = (uint32_t)ex_info.width;
			o.height = (uint32_t)ex_info.height;
			o.units = m.units;
			o.encoding = m.encoding;
			o.value_scale = m.value_scale;
			o.value_offset = m.value_offset;
			o.source_width = in_w;
			o.source_height = in_h;
			o.focal_x_px = m.focal_x_px;
			o.focal_y_px = m.focal_y_px;
			o.principal_x_px = m.principal_x_px;
			o.principal_y_px = m.principal_y_px;
			o.near_depth = m.near_depth;
			o.far_depth = m.far_depth;
			o.convergence_depth = m.convergence_depth;
			o.same_inference = 1;
			o.vendor_frame_id = ex_info.frame_id;
			if (use_oa && leia_lift_oa_relief(m.units, ex_info.inverse_depth_scale, sc.convergence_depth_m,
			                                  sc.depth_scale_m, &o.relief_scale, &o.relief_offset)) {
				o.relief_valid = 1;
			}
			s->depth_valid = true;
			if (depth_written != nullptr) {
				*depth_written = vk_depth_written;
			}
		}
	} else if (converted && use_oa) {
		// No depth with this convert (either lane: a NeurD without depth on it, or none asked
		// for): the anchor comes from NeurD's convergence, read back after the convert.
		plane_record(s, auto_conv, sc, anchor_from_nd_convergence(s, auto_conv, nd_conv));
	}
#endif

	g.latency_ns = g.latency_ns == 0 ? dt : (g.latency_ns * 7 + dt) / 8;
	if (vk || mtl) {
		return true;
	}
	out->data = static_cast<const uint8_t *>(res.data);
	out->width = (uint32_t)res.width;
	out->height = (uint32_t)res.height;
	out->stride = (uint32_t)res.stride;
	return true;
}

} // namespace

extern "C" bool
leia_lift_neurd_convert_cpu(struct leia_lift_neurd *lift,
                            uint64_t id,
                            const struct leia_conv_bgr8_image *in,
                            const struct leia_lift_neurd_params *params,
                            const float *viewpoints_m,
                            uint32_t viewpoint_floats,
                            struct leia_conv_bgr8_image *out)
{
	return convert_impl(lift, id, in, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, params, viewpoints_m,
	                    viewpoint_floats, out);
}

extern "C" bool
leia_lift_neurd_convert_vk(struct leia_lift_neurd *lift,
                           uint64_t id,
                           const struct leia_conv_vk_image *in,
                           const struct leia_lift_neurd_params *params,
                           const float *viewpoints_m,
                           uint32_t viewpoint_floats,
                           const struct leia_conv_vk_image *views,
                           const struct leia_conv_vk_image *depth,
                           bool *depth_written)
{
#ifdef DXR_LEIA_NEURD_HAS_VK
	if (in == nullptr || views == nullptr) {
		return false;
	}
	return convert_impl(lift, id, nullptr, in, views, depth, depth_written, nullptr, nullptr, params, viewpoints_m,
	                    viewpoint_floats, nullptr);
#else
	(void)lift;
	(void)id;
	(void)in;
	(void)params;
	(void)viewpoints_m;
	(void)viewpoint_floats;
	(void)views;
	(void)depth;
	if (depth_written != nullptr) {
		*depth_written = false;
	}
	return false;
#endif
}

extern "C" bool
leia_lift_neurd_get_depth(struct leia_lift_neurd *lift, uint64_t id, struct leia_lift_neurd_depth *out)
{
	if (lift == nullptr || out == nullptr) {
		return false;
	}
	for (const auto &it : lift->streams) {
		if (it.id == id && it.depth_valid) {
			*out = it.depth_out;
			return true;
		}
	}
	return false;
}

extern "C" bool
leia_lift_neurd_convert_mtl(struct leia_lift_neurd *lift,
                            uint64_t id,
                            const struct leia_conv_mtl_image *in,
                            const struct leia_lift_neurd_params *params,
                            const float *viewpoints_m,
                            uint32_t viewpoint_floats,
                            const struct leia_conv_mtl_image *views)
{
#ifdef DXR_LEIA_NEURD_HAS_MTL
	if (in == nullptr || views == nullptr) {
		return false;
	}
	return convert_impl(lift, id, nullptr, nullptr, nullptr, nullptr, nullptr, in, views, params, viewpoints_m,
	                    viewpoint_floats, nullptr);
#else
	(void)lift;
	(void)id;
	(void)in;
	(void)params;
	(void)viewpoints_m;
	(void)viewpoint_floats;
	(void)views;
	return false;
#endif
}
