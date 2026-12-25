// SPDX-License-Identifier: MIT
/*
 * Realme 8 Android CCCI FS/RPC service for the MT6785 mainline driver.
 * Protocol adapted from kalpakprod/mt6785-linux c9106500a, tools/rosemary-modem/
 * rosemary-modemd.c (MIT), derived from DrShadow34/cezanne-linux-port.
 * The kernel starts the modem. Only the FS/RPC ports belong to this daemon.
 * All modem writes go to a scratch copy of the device's own calibration data.
 * No AT commands, network registration or ModemManager callbacks are issued.
 *
 * CCCI packets as the rosemary-ccci driver passes them on its user-header
 * ports: a 16-byte header (u32 data[0], u32 length, u16 channel, u16 seq,
 * u32 reserved) and the payload. Requests and replies of the FS and RPC
 * services carry an op word and a list of arguments, each u32 length +
 * data padded to 4 bytes.
 *
 * The file service (CCCI channels 14 / 15, /dev/ccci_fs): the MD keeps its
 * NVRAM (calibration, IMEI, settings) and configuration files on the AP and
 * reaches them with FAT-style calls on drive letters. Behaviour (paths,
 * flags, error codes, reply layouts) follows MediaTek's ccci_fsd as seen in
 * MIUI 14's ccci_mdinit. Request: header
 * (reserved = request slot), u32 op, u32 argc, arguments. Reply: u32 op |
 * 0xffff0000, u32 count, results. Payloads longer than one packet are split
 * in 0xd80-byte chunks, each packet carrying the op word again, data[0]
 * bit 31 set on all but the last.
 *
 * The RPC requests (CCCI channels 32 / 33, /dev/ccci_rpc): board facts (GPIO
 * numbers and levels, SIM hot-plug EINT setup, device tree attributes,
 * system properties), the same layout; reply op | 0xffff0000. Semantics
 * follow MediaTek's port_rpc.c (kernel side ops) and ccci_rpcd (0x400f /
 * 0x4010).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>
#include <sys/vfs.h>
#include <linux/magic.h>
#ifdef __ANDROID__
#include <android/log.h>
#include <sys/system_properties.h>
#define INFO(...) __android_log_print(ANDROID_LOG_INFO, "nashc-modem", __VA_ARGS__)
static void modem_error(const char *format, ...) __attribute__((format(printf, 1, 2)));

static void modem_error(const char *format, ...)
{
	int saved_errno = errno;
	char message[256];
	va_list args;

	va_start(args, format);
	vsnprintf(message, sizeof(message), format, args);
	va_end(args);
	__android_log_write(ANDROID_LOG_ERROR, "nashc-modem", message);
	dprintf(STDERR_FILENO, "<3>nashc-modem: %s\n", message);
	errno = saved_errno;
}
#define ERROR(...) modem_error(__VA_ARGS__)
#else
#define INFO(...) do { fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } while (0)
#define ERROR(...) INFO(__VA_ARGS__)
#endif

#define SYS "/sys/devices/platform/10209000.modem"
#define SCRATCH "/mnt/vendor/nashc-modem"
#define MAX_REQUEST (1024U * 1024U)
#define MAX_PENDING 32
#define MAX_DEPTH 24
#define MORE		0x80000000u	/* data[0]: more fragments follow */
/*
 * The largest reply packet the kernel will accept on the file-service port:
 * CCCI_MTU + 16 header + 4 (the operation word the FS header carries), i.e. the
 * vendor's port_proxy.c:492-499 limit. A stream is split into chunks of CHUNK
 * payload bytes so that CHUNK + 20 stays inside it.
 */
#define FS_PKT_MAX	(3456 + 16 + 4)
#define CHUNK (FS_PKT_MAX - 20)
#define MAX_FILES	128
#define MAX_PATH	0x1000
#define STARTUP_RETRIES 40
#define STARTUP_RETRY_US 250000

/* FS error codes (ccci_fsd FS_ErrorConv and friends) */
#define E_PARAM		-2
#define E_TOO_MANY	-5
#define E_NO_MORE	-6
#define E_NOT_FOUND	-9
#define E_HANDLE	-10
#define E_ACCESS	-16
#define E_GENERIC	-18
#define E_DRIVE		-19
#define E_PATH_LONG	-49

/* RPC */
#define FS_NO_OP	-1
#define FS_PARAM_ERROR	-2
#define FS_FUNC_FAIL	-5
#define ERR_QUERY_STRING -11

/* Never log file names, property values, packet contents or subscriber data. */
static unsigned fs_errors, rpc_errors, fs_missing;

/* ---- byte buffers ------------------------------------------------------ */

struct buf {
	unsigned char *p;
	size_t len, cap;
};

static void buf_grow(struct buf *b, size_t n)
{
	if (n > 4 * MAX_REQUEST || b->len > 4 * MAX_REQUEST - n) exit(1);
	if (b->len + n <= b->cap)
		return;
	b->cap = (b->len + n) * 2 + 64;
	b->p = realloc(b->p, b->cap);
	if (!b->p) {
		perror("realloc");
		exit(1);
	}
}

static void buf_add(struct buf *b, const void *p, size_t n)
{
	buf_grow(b, n);
	if (n)
		memcpy(b->p + b->len, p, n);
	b->len += n;
}

static void buf_u32(struct buf *b, uint32_t v)
{
	unsigned char x[4] = { v, v >> 8, v >> 16, v >> 24 };

	buf_add(b, x, 4);
}

static uint32_t get_u32(const unsigned char *p)
{
	return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

static void put_u32(unsigned char *p, uint32_t v)
{
	p[0] = v;
	p[1] = v >> 8;
	p[2] = v >> 16;
	p[3] = v >> 24;
}

/* an argument or a result: bytes (NULL p with len 0 is b'') */
struct arg {
	const unsigned char *p;
	size_t len;
};

/* results of one reply: copies of the bytes (buffers kept for reuse) */
struct res {
	struct buf *items;
	int n, cap;
};

static struct buf *res_new(struct res *r)
{
	struct buf *b;

	if (r->n == r->cap) {
		r->items = realloc(r->items, (r->cap + 8) * sizeof(*r->items));
		if (!r->items) {
			perror("realloc");
			exit(1);
		}
		memset(r->items + r->cap, 0, 8 * sizeof(*r->items));
		r->cap += 8;
	}
	b = &r->items[r->n++];
	b->len = 0;
	return b;
}

static void res_u32(struct res *r, int64_t v)
{
	buf_u32(res_new(r), (uint32_t)v);
}

static void res_bytes(struct res *r, const void *p, size_t n)
{
	buf_add(res_new(r), p, n);
}

static void res_clear(struct res *r)
{
	r->n = 0;
}

/* ---- "exceptions": a bad argument ends the op (Python TypeError etc.) --- */

static jmp_buf *bad_jmp;
static char bad_msg[160];

static void __attribute__((noreturn)) bad_args(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(bad_msg, sizeof(bad_msg), fmt, ap);
	va_end(ap);
	longjmp(*bad_jmp, 1);
}

/* i32(b): the first 4 bytes, signed */
static int32_t i32(const struct arg *a)
{
	if (a->len < 4)
		bad_args("unpack requires a buffer of 4 bytes");
	return (int32_t)get_u32(a->p);
}

/* argument i, or the op's TypeError */
#define ARG(i)	((i) < argc ? &args[i] : (bad_args("missing argument %d", (i) + 1), &args[0]))

/* ---- the argument list ------------------------------------------------- */

/* count arguments from buf at off; NULL (msg set) when truncated */
static struct arg *lv_parse(const unsigned char *buf, size_t len, uint32_t count,
			    size_t off, int *argc, const char **msg)
{
	struct arg *a = NULL;
	uint32_t i;

	*argc = 0;
	if (count > 64) { *msg = "too many arguments"; return NULL; }
	for (i = 0; i < count; i++) {
		uint32_t n;

		if (off + 4 > len) {
			*msg = "argument list truncated";
			free(a);
			return NULL;
		}
		n = get_u32(buf + off);
		if (off + 4 + (uint64_t)n > len) {
			*msg = "argument longer than packet";
			free(a);
			return NULL;
		}
		a = realloc(a, (i + 1) * sizeof(*a));
		if (!a) exit(1);
		a[i] = (struct arg){ buf + off + 4, n };
		off += 4 + (((uint64_t)n + 3) & ~(uint64_t)3);
	}
	*argc = count;
	return a ? a : malloc(1);
}

static void lv_pack(struct buf *out, const struct res *r)
{
	static const unsigned char zero[4];
	int i;

	for (i = 0; i < r->n; i++) {
		buf_u32(out, r->items[i].len);
		buf_add(out, r->items[i].p, r->items[i].len);
		buf_add(out, zero, -r->items[i].len & 3);
	}
}

/* a packet: header (the driver fills in length and channel) + payload */
static void make_pkt(struct buf *out, uint32_t d0, uint32_t rsv, const void *p, size_t n)
{
	unsigned char h[16];

	put_u32(h, d0);
	put_u32(h + 4, 16 + n);
	h[8] = h[9] = h[10] = h[11] = 0;	/* channel 0, seq 0 */
	put_u32(h + 12, rsv);
	out->len = 0;
	buf_add(out, h, 16);
	buf_add(out, p, n);
}

/* ---- text: Python's decodings ------------------------------------------ */

/* append code point c as UTF-8 */
static void utf8_put(struct buf *b, uint32_t c)
{
	unsigned char x[4];
	int n;

	if (c < 0x80) {
		x[0] = c;
		n = 1;
	} else if (c < 0x800) {
		x[0] = 0xc0 | c >> 6;
		x[1] = 0x80 | (c & 0x3f);
		n = 2;
	} else if (c < 0x10000) {
		x[0] = 0xe0 | c >> 12;
		x[1] = 0x80 | (c >> 6 & 0x3f);
		x[2] = 0x80 | (c & 0x3f);
		n = 3;
	} else {
		x[0] = 0xf0 | c >> 18;
		x[1] = 0x80 | (c >> 12 & 0x3f);
		x[2] = 0x80 | (c >> 6 & 0x3f);
		x[3] = 0x80 | (c & 0x3f);
		n = 4;
	}
	buf_add(b, x, n);
}

/*
 * wstr(): the MD's UTF-16LE path argument, decoded with errors='replace'
 * and cut at the first NUL; code points into cp (count returned)
 */
static size_t utf16_decode(const struct arg *a, uint32_t *cp, size_t max)
{
	size_t i = 0, n = 0;

	while (i < a->len && n < max) {
		uint32_t u, v;

		if (i + 1 >= a->len) {		/* a lone trailing byte */
			cp[n++] = 0xfffd;
			break;
		}
		u = a->p[i] | a->p[i + 1] << 8;
		i += 2;
		if (u >= 0xd800 && u < 0xdc00) {
			if (i + 1 < a->len) {
				v = a->p[i] | a->p[i + 1] << 8;
				if (v >= 0xdc00 && v < 0xe000) {
					i += 2;
					u = 0x10000 + ((u - 0xd800) << 10) + (v - 0xdc00);
				} else {
					u = 0xfffd;
				}
			} else {
				u = 0xfffd;
				/* the odd byte after it is replaced too */
				if (i < a->len) {
					cp[n++] = u;
					u = 0xfffd;
					i = a->len;
				}
			}
		} else if (u >= 0xdc00 && u < 0xe000) {
			u = 0xfffd;
		}
		if (!u)
			break;
		cp[n++] = u;
	}
	return n;
}

static void cps_to_utf8(struct buf *b, const uint32_t *cp, size_t n)
{
	size_t i;

	for (i = 0; i < n; i++)
		utf8_put(b, cp[i]);
}

/* a file name from readdir as code points (surrogateescape: bytes >= 0x80
 * that are no valid UTF-8 become U+DC80..U+DCFF) */
static size_t fsname_decode(const char *s, uint32_t *cp, size_t max)
{
	const unsigned char *p = (const unsigned char *)s;
	size_t n = 0;

	while (*p && n < max) {
		uint32_t c = *p;
		int k = c < 0x80 ? 0 : (c & 0xe0) == 0xc0 ? 1 : (c & 0xf0) == 0xe0 ? 2 :
			(c & 0xf8) == 0xf0 ? 3 : -1, j;
		uint32_t v;

		if (k > 0) {
			v = c & (0x3f >> k);
			for (j = 1; j <= k; j++) {
				if ((p[j] & 0xc0) != 0x80)
					break;
				v = v << 6 | (p[j] & 0x3f);
			}
			if (j > k && !((k == 1 && v < 0x80) || (k == 2 && v < 0x800) ||
				       (k == 3 && (v < 0x10000 || v > 0x10ffff)) ||
				       (v >= 0xd800 && v < 0xe000))) {
				cp[n++] = v;
				p += k + 1;
				continue;
			}
			k = -1;
		}
		if (k < 0) {
			cp[n++] = 0xdc00 + *p++;
			continue;
		}
		cp[n++] = c;
		p++;
	}
	return n;
}

/* str.upper() for what NVRAM names hold (ASCII, Latin-1 letters) */
static uint32_t cp_upper(uint32_t c)
{
	if (c >= 'a' && c <= 'z')
		return c - 32;
	if ((c >= 0xe0 && c <= 0xfe && c != 0xf7))
		return c - 32;
	if (c == 0xff)
		return 0x178;
	if (c == 0xb5)
		return 0x39c;
	return c;
}

/* cstr(): up to the first NUL, decoded as ASCII with errors='replace' */
static void cstr(const struct arg *a, size_t from, size_t to, char *out, size_t size)
{
	struct buf b = { 0 };
	size_t i;

	for (i = from; i < to && i < a->len && a->p[i]; i++) {
		if (a->p[i] < 0x80)
			buf_add(&b, &a->p[i], 1);
		else
			utf8_put(&b, 0xfffd);
	}
	buf_add(&b, "", 1);
	snprintf(out, size, "%s", (char *)b.p);
	free(b.p);
}

/* RMX3085 F.12 DTBO fragment 73, in AP and modem numbering. */
static const struct {
	const char *name;
	int pin, md;
} gpios[] = {
	{ "GPIO_SIM1_HOT_PLUG", 140, 140 },
	{ "GPIO_SIM2_HOT_PLUG", 141, 141 },
	{ "GPIO_SIM2_SCLK", 131, 131 },
	{ "GPIO_SIM2_SRST", 132, 132 },
	{ "GPIO_SIM2_SIO", 133, 133 },
	{ "GPIO_SIM1_SIO", 128, 128 },
	{ "GPIO_SIM1_SRST", 129, 129 },
	{ "GPIO_SIM1_SCLK", 130, 130 },
	{ "GPIO_FDD_BAND_SUPPORT_DETECT_1ST_PIN", 87, 87 },
	{ "GPIO_FDD_BAND_SUPPORT_DETECT_2ND_PIN", 88, 88 },
	{ "GPIO_FDD_BAND_SUPPORT_DETECT_3RD_PIN", 74, 74 },
	{ "GPIO_FDD_BAND_SUPPORT_DETECT_4TH_PIN", 73, 73 },
	{ NULL, 0, 0 },
};

/* names the MD uses for some of them (BSP port_rpc.c gpio_mapping_table) */
static const char *gpio_alias(const char *name, char *buf, size_t size)
{
	static const char *const ord[] = { "1ST", "2ND", "3RD", "4TH", "5TH", "6TH",
					   "7TH", "8TH", "9TH", "ATH" };
	static const char keys[] = "123456789A";
	const char *pre = "GPIO_FDD_Band_Support_Detection_";
	size_t n = strlen(pre);

	if (!strncmp(name, pre, n) && name[n] && !name[n + 1] && strchr(keys, name[n])) {
		snprintf(buf, size, "GPIO_FDD_BAND_SUPPORT_DETECT_%s_PIN",
			 ord[strchr(keys, name[n]) - keys]);
		return buf;
	}
	return name;
}

static int gpio_lookup(const char *name, int *pin, int *md)
{
	char buf[64];
	int i;

	name = gpio_alias(name, buf, sizeof(buf));
	for (i = 0; gpios[i].name; i++)
		if (!strcmp(gpios[i].name, name)) {
			*pin = gpios[i].pin;
			*md = gpios[i].md;
			return 1;
		}
	return 0;
}

/* SIM slot, debounce in ms, polarity, sensitivity, socket, dedicated, source.
 * Stock DTBO fragments 86 and 87 describe both sockets on this board. */
static const struct {
	const char *name;
	int v[7];
} eints[] = {
	{ "MD1_SIM1_HOT_PLUG_EINT", { 0, 50, 0, 0, 0, 0, 1 } },
	{ "MD1_SIM2_HOT_PLUG_EINT", { 1, 50, 0, 0, 0, 0, 2 } },
	{ NULL, { 0 } },
};

static char rpc_trace[3072];
static size_t rpc_trace_len;

static void rpc_record(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

static void rpc_record(const char *fmt, ...)
{
	char line[220];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	if (n <= 0)
		return;
	INFO("%s", line);
	if (rpc_trace_len + (size_t)n + 2 < sizeof(rpc_trace)) {
		if (rpc_trace_len > 0)
			rpc_trace[rpc_trace_len++] = ';';
		size_t copy_len = (size_t)n < sizeof(line) ? (size_t)n : sizeof(line) - 1;
		if (rpc_trace_len + copy_len < sizeof(rpc_trace)) {
			memcpy(rpc_trace + rpc_trace_len, line, copy_len);
			rpc_trace_len += copy_len;
			rpc_trace[rpc_trace_len] = '\0';
		}
	}
#ifdef __ANDROID__
	FILE *f = fopen(SCRATCH "/rpc.log", "ae");
	if (f) {
		fprintf(f, "%s\n", line);
		fclose(f);
	}
#endif
}

static void rpc_dump_trace(const char *state)
{
	if (!rpc_trace_len)
		return;
	if (!strcmp(state, "exception") || !strcmp(state, "ready")) {
		for (size_t off = 0; off < rpc_trace_len; off += 200) {
			size_t chunk = rpc_trace_len - off;
			if (chunk > 200)
				chunk = 200;
			INFO("rpc_trace(%s +%zu): %.*s", state, off, (int)chunk, rpc_trace + off);
#ifdef __ANDROID__
			__android_log_buf_print(LOG_ID_RADIO, ANDROID_LOG_INFO, "nashc-modem",
						"rpc_trace(%s +%zu): %.*s", state, off, (int)chunk,
						rpc_trace + off);
#endif
			if (!strcmp(state, "exception"))
				ERROR("rpc_trace(%s +%zu): %.*s", state, off, (int)chunk, rpc_trace + off);
#ifdef __ANDROID__
			else
				dprintf(STDERR_FILENO, "<6>nashc-modem: rpc_trace(%s +%zu): %.*s\n",
					state, off, (int)chunk, rpc_trace + off);
#endif
		}
	}
}

static int prop_blocked(const char *key)
{
	static const char *const deny[] = {
		"serialno", "imei", "imsi", "iccid", "mac", "bdaddr",
	};
	for (size_t i = 0; i < sizeof(deny) / sizeof(deny[0]); ++i) {
		if (strstr(key, deny[i]))
			return 1;
	}
	return 0;
}

#ifdef __ANDROID__
static int prop_allowed_prefix(const char *key)
{
	static const char *const prefixes[] = {
		"ro.", "persist.radio.", "persist.vendor.", "persist.sys.", "vendor.",
	};
	for (size_t i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); ++i) {
		if (!strncmp(key, prefixes[i], strlen(prefixes[i])))
			return 1;
	}
	return 0;
}
#endif

static const char *properties_get(const char *key)
{
	static const struct {
		const char *key;
		const char *val;
	} defaults[] = {
		{ "ro.product.hw", "20732" },
		{ "ro.vendor.oplus.market.name", "RMX3085" },
		{ "ro.vendor.mtk_md3_support", "0" },
		{ "ro.vendor.md_prop_ver", "1" },
		{ "ro.vendor.mtk_protocol1_rat_config", "Lf/Lt/W/G" },
		{ "ro.vendor.mtk_single_bin_modem_support", "1" },
		{ "ro.vendor.mtk_md_world_mode_support", "1" },
		{ "ro.vendor.mtk_ril_mode", "c6m_1rild" },
		{ "ro.vendor.mtk_sim_card_onoff", "3" },
		{ "ro.vendor.mtk_external_sim_support", "1" },
		{ "ro.vendor.mtk_external_sim_only_slots", "0" },
		{ "ro.vendor.mtk_c2k_lte_mode", "0" },
		{ "ro.vendor.mtk_eccci_c2k", "1" },
		{ "ro.vendor.mediatek.platform", "MT6785" },
		{ "ro.telephony.default_network", "9,9,9,9" },
		{ "ro.telephony.sim.count", "2" },
	};
	if (prop_blocked(key))
		return "";
#ifdef __ANDROID__
	static char value[PROP_VALUE_MAX];
	if (prop_allowed_prefix(key) && __system_property_get(key, value) > 0)
		return value;
#endif
	for (size_t i = 0; i < sizeof(defaults) / sizeof(defaults[0]); ++i) {
		if (!strcmp(key, defaults[i].key))
			return defaults[i].val;
	}
	return "";
}

static int read_int_file(const char *path, int *out)
{
	FILE *file = fopen(path, "re");
	int value;

	if (!file)
		return -1;
	if (fscanf(file, "%d", &value) != 1) {
		fclose(file);
		return -1;
	}
	fclose(file);
	*out = value;
	return 0;
}

static const char *auxadc_iio_root = "/sys/bus/iio/devices";

static int find_auxadc_iio_dir(char *out, size_t size)
{
	DIR *dir = opendir(auxadc_iio_root);
	struct dirent *de;

	if (!dir)
		return -1;
	while ((de = readdir(dir)) != NULL) {
		char name_path[PATH_MAX];
		char name[64];
		FILE *file;

		if (strncmp(de->d_name, "iio:device", 10) != 0)
			continue;
		if ((size_t)snprintf(name_path, sizeof(name_path), "%s/%s/name",
				     auxadc_iio_root, de->d_name) >= sizeof(name_path))
			continue;
		file = fopen(name_path, "re");
		if (!file)
			continue;
		if (!fgets(name, sizeof(name), file)) {
			fclose(file);
			continue;
		}
		fclose(file);
		name[strcspn(name, "\r\n")] = '\0';
		if (strcmp(name, "11001000.auxadc") == 0 ||
		    strcmp(name, "mt6577-auxadc") == 0 ||
		    (strstr(name, "auxadc") != NULL &&
		     strstr(name, "mt635") == NULL &&
		     strstr(name, "pmic") == NULL)) {
			snprintf(out, size, "%s/%s", auxadc_iio_root, de->d_name);
			closedir(dir);
			return 0;
		}
	}
	closedir(dir);
	return -1;
}

static int auxadc_read_raw(int ch)
{
	char dev_dir[PATH_MAX];
	char attr_path[PATH_MAX];
	int raw = -1;
	int mv = -1;

	if (ch < 0 || ch > 15 || find_auxadc_iio_dir(dev_dir, sizeof(dev_dir)) < 0)
		return -1;
	if ((size_t)snprintf(attr_path, sizeof(attr_path),
			     "%s/in_voltage%d_raw", dev_dir, ch) < sizeof(attr_path) &&
	    read_int_file(attr_path, &raw) == 0 && raw >= 0)
		return raw;
	if ((size_t)snprintf(attr_path, sizeof(attr_path),
			     "%s/in_voltage%d_input", dev_dir, ch) < sizeof(attr_path) &&
	    read_int_file(attr_path, &mv) == 0 && mv >= 0) {
		int scaled = (mv * 4096 + 750) / 1500;
		return scaled > 4095 ? 4095 : scaled;
	}
	return -1;
}

/* No debugfs access or pin remuxing. Read only the board signals exported
 * by the MT6785 pin controller. Missing signals use the protocol's unavailable value. */
static int gpio_level(long long pin)
{
	char line[64];
	int number, level;
	FILE *file = fopen("/sys/devices/platform/soc/10005000.pinctrl/modem_inputs", "re");
	if (!file) return -1;
	while (fgets(line, sizeof(line), file)) {
		if (sscanf(line, "%d %d", &number, &level) == 2 && number == pin) {
			fclose(file);
			return level;
		}
	}
	fclose(file);
	return -1;
}

static void rpc_gpio_adc(const struct arg *req, struct res *r);

static void rpc_op(uint32_t opc, struct arg *args, int argc, struct res *r)
{
	char name[160];
	int pin, md, i;

	switch (opc) {
	case 0x4001:	/* GET_TDD_EINT_NUM: no TDD EINTs on this board */
		cstr(ARG(0), 0, SIZE_MAX, name, sizeof(name));
		rpc_record("rpc %04x(%s)=FAIL", opc, name);
		res_u32(r, FS_FUNC_FAIL);
		res_u32(r, FS_FUNC_FAIL);
		break;
	case 0x4003: {	/* GET_ADC_NUM */
		char dev_dir[PATH_MAX];
		int ch = FS_FUNC_FAIL;

		cstr(ARG(0), 0, SIZE_MAX, name, sizeof(name));
		if (strcmp(name, "ADC_FDD_Rf_Params_Dynamic_Custom") == 0 &&
		    find_auxadc_iio_dir(dev_dir, sizeof(dev_dir)) == 0)
			ch = 2;
		rpc_record("rpc 4003(%s)=%d", name, ch);
		res_u32(r, ch);
		res_u32(r, ch);
		break;
	}
	case 0x4002: {
		int n;

		cstr(ARG(0), 0, SIZE_MAX, name, sizeof(name));
		n = gpio_lookup(name, &pin, &md) ? md : FS_FUNC_FAIL;
		rpc_record("rpc GPIO(%s)=%d", name, n);
		res_u32(r, n);
		res_u32(r, n);
		break;
	}
	case 0x4004:	/* GET_EMI_CLK_TYPE: not provided (as stock) */
		for (i = 0; i < 3; i++)
			res_u32(r, FS_FUNC_FAIL);
		break;
	case 0x4005: {
		int t, k, v;

		ARG(2);
		cstr(ARG(0), 0, SIZE_MAX, name, sizeof(name));
		t = i32(ARG(2));
		for (k = 0; eints[k].name && strcmp(eints[k].name, name); k++)
			;
		if (!eints[k].name || t < 0 || t >= 7) {
			v = eints[k].name ? -12 : ERR_QUERY_STRING;
			res_u32(r, v);
			res_u32(r, v);
			break;
		}
		v = eints[k].v[t];
		if (v < 0) {
			res_u32(r, ERR_QUERY_STRING);
			res_u32(r, ERR_QUERY_STRING);
		} else {
			res_u32(r, 0);
			res_u32(r, v);
		}
		break;
	}
	case 0x4006: {
		int32_t num = i32(ARG(0));
		int v = gpio_level(num);

		rpc_record("rpc gpio(%d)=%d", num, v);
		res_u32(r, v);
		res_u32(r, v);
		break;
	}
	case 0x4007: {	/* GET_ADC_VAL */
		int32_t ch = i32(ARG(0));
		int v = auxadc_read_raw(ch);

		rpc_record("rpc 4007(ch=%d)=%d", ch, v);
		res_u32(r, v);
		res_u32(r, v);
		break;
	}
	case 0x4009:
		rpc_gpio_adc(ARG(0), r);
		rpc_record("rpc 4009(n=%d)", r->n);
		break;
	case 0x400d:	/* CCCI_LHIF_MAPPING: no ccmni queue remap needed yet */
		rpc_record("rpc 400d=0");
		res_u32(r, 0);
		res_u32(r, 0);
		break;
	case 0x400e: {
		const struct arg *req = ARG(0);
		unsigned char out[68];

		cstr(req, 2, 66, name, sizeof(name));
		memset(out, 0x0f, sizeof(out));
		if (!req->len)
			bad_args("index out of range");
		rpc_record("rpc DT(%s,%u)=0x0f", name, (unsigned)req->p[0]);
		/* Use the stock missing-attribute sentinel for unverified RF values. */
		res_u32(r, 0);
		res_bytes(r, out, sizeof(out));
		break;
	}
	case 0x400f: {
		const char *v;

		cstr(ARG(0), 0, SIZE_MAX, name, sizeof(name));
		v = properties_get(name);
		rpc_record("prop %s=%s", name, *v ? v : "<>");
		res_u32(r, strlen(v));
		res_bytes(r, v, strlen(v) + 1);
		break;
	}
	case 0x4010:	/* SAR_TABLE_IDX_QUERY: no SAR sensor input; MD keeps its default */
		rpc_record("rpc 4010=0");
		res_u32(r, 0);
		res_u32(r, 0);
		break;
	case 0x4013:	/* QUERY_CARD_TYPE: the stock kernel echoes the request */
		rpc_record("rpc 4013(argc=%d)", argc);
		for (i = 0; i < argc; i++)
			res_bytes(r, args[i].p, args[i].len);
		break;
	case 0x4321:	/* IT_OP: loopback test */
		res_u32(r, 1);
		res_u32(r, 0xa5a5);
		break;
	default:
		rpc_record("rpc UNHANDLED(%04x,argc=%d,len=%zu)",
			   opc, argc, argc > 0 ? args[0].len : (size_t)0);
		r->n = -1;	/* unknown */
	}
}


static void rpc_gpio_adc(const struct arg *req, struct res *r)
{
	int v2 = req->len != 2 + 3 * 34 + 12 + 33 + 8, n = v2 ? 10 : 3, i, pin, md;
	size_t off = v2 ? 4 : 2;
	unsigned int mask, valid;
	char names[10][160];
	uint32_t nums[10], out_num[10] = { 0 }, out_val[10] = { 0 };
	struct buf pk = { 0 };

	if (req->len < off)
		bad_args("unpack_from requires a buffer of at least %zu bytes", off);
	if (v2) {
		mask = req->p[0] | req->p[1] << 8;
		valid = req->p[2] | req->p[3] << 8;
	} else {
		mask = req->p[0];
		valid = req->p[1];
	}
	for (i = 0; i < n; i++)
		cstr(req, off + 34 * i, off + 34 * (i + 1), names[i], sizeof(names[i]));
	if (req->len < off + 34 * n + 4 * n)
		bad_args("unpack_from requires a buffer of at least %zu bytes",
			 off + 34 * n + 4 * n);
	for (i = 0; i < n; i++)
		nums[i] = get_u32(req->p + off + 34 * n + 4 * i);
	for (i = 0; i < n; i++) {
		int g;

		if (!(valid & 1u << i))
			continue;
		g = gpio_lookup(names[i], &pin, &md);
		if (mask & 1 && g)
			out_num[i] = md;
		if (mask & 2)
			out_val[i] = (uint32_t)gpio_level(mask & 1 && g ? pin : (long long)nums[i]);
	}
	for (i = 0; i < n; i++)
		buf_u32(&pk, out_num[i]);
	for (i = 0; i < n; i++)
		buf_u32(&pk, out_val[i]);
	uint32_t adc_num = 0;
	uint32_t adc_val = 0;
	if (v2) {
		char dev_dir[PATH_MAX];
		if ((mask & 0x10) && find_auxadc_iio_dir(dev_dir, sizeof(dev_dir)) == 0)
			adc_num = 2;
		if (mask & 0x20) {
			int v = auxadc_read_raw(2);
			uint32_t times = req->len >= 0x1a9 ? get_u32(req->p + 0x1a5) : 1;
			if (times == 0)
				times = 1;
			else if (times > 64)
				times = 64;
			if (v >= 0)
				adc_val = (uint32_t)v * times;
		}
	}
	buf_u32(&pk, adc_num);
	buf_u32(&pk, adc_val);
	res_u32(r, 0);
	res_bytes(r, pk.p, pk.len);
	free(pk.p);
}

/* one RPC request: the reply packet into out (len 0: none) */
static void rpc_packet(const unsigned char *pkt, size_t len, struct buf *out)
{
	static struct res r;
	uint32_t slot = get_u32(pkt + 12), opc, argc;
	const unsigned char *body = pkt + 16;
	size_t blen = len - 16;
	struct arg *args;
	const char *msg;
	struct buf payload = { 0 };
	jmp_buf jb;
	int n, i;

	out->len = 0;
	if (blen < 8) {
		rpc_errors++;
		return;
	}
	opc = get_u32(body);
	argc = get_u32(body + 4);
	res_clear(&r);
	args = lv_parse(body, blen, argc, 8, &n, &msg);
	if (!args) {
		rpc_errors++;
		res_u32(&r, FS_PARAM_ERROR);
		res_u32(&r, FS_PARAM_ERROR);
	} else {
		bad_jmp = &jb;
		if (setjmp(jb)) {
			rpc_errors++;
			res_clear(&r);
			res_u32(&r, FS_PARAM_ERROR);
			res_u32(&r, FS_PARAM_ERROR);
		} else {
			rpc_op(opc, args, n, &r);
			if (r.n < 0) {
				res_clear(&r);
				rpc_errors++;
				res_u32(&r, FS_NO_OP);
			}
		}
		free(args);
	}
	buf_u32(&payload, opc | 0xffff0000);
	buf_u32(&payload, r.n);
	lv_pack(&payload, &r);
	make_pkt(out, 0, slot, payload.p, payload.len);
	free(payload.p);
	for (i = 0; i < r.n; i++)
		r.items[i].len = 0;
}

/* Every drive is a direct child of a private directory on tmpfs. */
struct volume { const char *letter, *source; };
static const struct volume volumes[] = {
	{ "Z", "/mnt/vendor/nvdata/md" }, { "X", "/mnt/vendor/protect_f/md" },
	{ "Y", "/mnt/vendor/protect_s/md" }, { "V", "/mnt/vendor/nvdata/md_cmn" },
	{ "S", "/mnt/vendor/nvcfg" }, { "W", "/vendor/firmware" },
	{ "T", "/vendor/etc/mdota" }, { "R", "/vendor/etc/md" },
	{ "U", NULL }, { "Q", NULL }, { NULL, NULL },
};

static const char *drive(uint32_t c)
{
	for (int i = 0; volumes[i].letter; ++i)
		if (c == (unsigned char)volumes[i].letter[0])
			return volumes[i].letter;
	return NULL;
}

/* results per reply (the MD asserts on any other count); default 1 */
static int nres(uint32_t opc)
{
	switch (opc) {
	case 0x1017: return 0;
	case 0x1004: case 0x1009: case 0x100e: case 0x1011: case 0x101e:
	case 0x101f: case 0x1025: return 2;
	case 0x1003: case 0x1012: case 0x1013: case 0x1024: return 3;
	case 0x1022: return 4;
	}
	return 1;
}

static int err_conv(int e)
{
	return e == EMFILE ? E_TOO_MANY : e == EACCES ? E_ACCESS :
	       e == ENOENT ? E_NOT_FOUND : E_GENERIC;
}

/* an open file (fd >= 0) or a search (fd -1) */
struct file {
	int used, fd;
	char *path;
	/* search state */
	char *dir;
	char **names;
	size_t nnames, next;
	uint32_t pat[MAX_PATH];
	size_t npat;
	unsigned char want, mask;
	int32_t maxlen;
};

static struct file files[MAX_FILES + 1];
static char *root;

struct pending {
	uint32_t slot;
	struct buf body;
	struct pending *next;
};

static struct pending *pending;

/* The tree is fresh, private, and contains only directories and regular files.
 * No protocol operation creates links. Never resolve a path above a drive root. */
static int fs_path_cp(const uint32_t *cp, size_t n, char **out)
{
	struct buf b = { 0 };
	if (n < 2 || cp[1] != ':') return E_DRIVE;
	const char *base = drive(cp_upper(cp[0]));
	if (!base) return E_DRIVE;
	buf_add(&b, root, strlen(root));
	buf_add(&b, "/", 1);
	buf_add(&b, base, 1);
	buf_add(&b, "/", 1);
	unsigned depth = 0;
	for (size_t i = 2; i < n;) {
		if (cp[i] == '/' || cp[i] == '\\') { ++i; continue; }
		size_t start = i;
		while (i < n && cp[i] != '/' && cp[i] != '\\') ++i;
		if (i - start == 1 && cp[start] == '.') continue;
		if (i - start == 2 && cp[start] == '.' && cp[start + 1] == '.') {
			free(b.p);
			return E_ACCESS;
		}
		if (++depth > MAX_DEPTH) { free(b.p); return E_PATH_LONG; }
		if (depth > 1) buf_add(&b, "/", 1);
		cps_to_utf8(&b, cp + start, i - start);
	}
	if (b.len >= MAX_PATH) { free(b.p); return E_PATH_LONG; }
	buf_add(&b, "", 1);
	*out = (char *)b.p;
	return 0;
}

static int drive_root(const char *path)
{
	return strlen(path) <= strlen(root) + 3;
}

static int fs_path(const struct arg *w, char **out)
{
	static uint32_t cp[MAX_PATH * 2];

	return fs_path_cp(cp, utf16_decode(w, cp, sizeof(cp) / sizeof(*cp)), out);
}

static struct file *get_file(const struct arg *h)
{
	int32_t i = i32(h);

	return i > 0 && i <= MAX_FILES && files[i].used ? &files[i] : NULL;
}

static void free_search(struct file *f)
{
	size_t i;

	for (i = 0; i < f->nnames; i++)
		free(f->names[i]);
	free(f->names);
	free(f->dir);
	f->names = NULL;
	f->dir = NULL;
	f->nnames = f->next = 0;
}

static void release(int h)
{
	free(files[h].path);
	free_search(&files[h]);
	memset(&files[h], 0, sizeof(files[h]));
}

static int free_handle(void)
{
	int h;

	for (h = 1; h <= MAX_FILES; h++)
		if (!files[h].used)
			return h;
	return 0;
}

static int fs_open_path(const struct arg *wpath, uint32_t flags)
{
	int mode, h, fd, r;
	char *p;

	r = fs_path(wpath, &p);
	if (r)
		return r;
	mode = flags & 0x100 ? O_RDONLY : O_RDWR;
	if (flags & 0x10000)
		mode = O_RDWR | O_CREAT;
	if (flags & 0x20000)
		mode = O_RDWR | O_CREAT | O_TRUNC;
	if (flags & 0x10000000)
		mode |= O_NONBLOCK;
	h = free_handle();
	if (!h) {
		free(p);
		return E_TOO_MANY;
	}
	fd = open(p, mode | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (fd < 0) {
		int err = err_conv(errno);
		if (err == E_NOT_FOUND) ++fs_missing;
		else ++fs_errors;
		free(p);
		return err;
	}
	files[h] = (struct file){ .used = 1, .fd = fd, .path = p };
	return h;
}

static int fs_close_handle(int32_t h)
{
	int fd;

	if (!(h > 0 && h <= MAX_FILES && files[h].used))
		return E_HANDLE;
	fd = files[h].fd;
	release(h);
	if (fd < 0)
		return 0;
	return close(fd) ? err_conv(errno) : 0;
}

static void fs_close_all(void)
{
	int h;

	for (h = 1; h <= MAX_FILES; h++)
		if (files[h].used)
			fs_close_handle(h);
}

/* the fd of an open file; a search handle is a bad argument (TypeError) */
static int file_fd(struct file *f)
{
	if (f->fd < 0)
		bad_args("'NoneType' object cannot be interpreted as an integer");
	return f->fd;
}

/* os.read(fd, n) for n >= 0: one read of up to n bytes */
static ssize_t read_up_to(int fd, int64_t n, unsigned char **data)
{
	struct stat st;
	size_t want = n > MAX_REQUEST ? MAX_REQUEST : (size_t)n;
	ssize_t got;

	/* a regular file cannot give more than what is left in it */
	if (!fstat(fd, &st) && S_ISREG(st.st_mode)) {
		off_t pos = lseek(fd, 0, SEEK_CUR);
		int64_t left = pos >= 0 && st.st_size > pos ? st.st_size - pos : 0;

		if ((int64_t)want > left)
			want = left;
	} else if (want > (1 << 20)) {
		want = 1 << 20;
	}
	*data = malloc(want ? want : 1);
	got = read(fd, *data, want);
	return got;
}

/* Python slice b[:n] length */
static size_t slice_len(size_t len, int64_t n)
{
	if (n < 0)
		return (int64_t)len + n > 0 ? (size_t)((int64_t)len + n) : 0;
	return (uint64_t)n < len ? (size_t)n : len;
}

/* posixpath.dirname */
static char *py_dirname(const char *p)
{
	const char *s = strrchr(p, '/');
	size_t n = s ? (size_t)(s - p) + 1 : 0, k = n;
	char *d;

	while (k > 0 && p[k - 1] == '/')
		k--;
	if (k == 0)
		k = n;		/* all slashes: kept */
	d = strndup(p, k);
	return d;
}

/* posixpath.join(a, b) */
static char *py_join(const char *a, const char *b)
{
	char *r;

	if (b[0] == '/')
		return strdup(b);
	if (!a[0] || a[strlen(a) - 1] == '/') {
		if (asprintf(&r, "%s%s", a, b) < 0)
			exit(1);
	} else if (asprintf(&r, "%s/%s", a, b) < 0) {
		exit(1);
	}
	return r;
}

static char *rstrip_slash(const char *p)
{
	size_t n = strlen(p);

	while (n && p[n - 1] == '/')
		n--;
	return strndup(p, n);
}

static int is_dir(const char *p)
{
	struct stat st;

	return !stat(p, &st) && S_ISDIR(st.st_mode);
}

/* FAT attributes of a host path: 0x10 directory, 0x01 read-only; -1 */
static int attributes(const char *p)
{
	struct stat st;

	if (stat(p, &st))
		return -1;
	return (access(p, W_OK) ? 1 : 0) | (S_ISDIR(st.st_mode) ? 0x10 : 0);
}

static uint32_t dos_time(time_t t)
{
	struct tm tm;
	int64_t v;

	localtime_r(&t, &tm);
	v = (int64_t)(tm.tm_year + 1900 - 1980) * (1 << 25) | (int64_t)(tm.tm_mon + 1) << 21 |
	    (int64_t)tm.tm_mday << 16 | tm.tm_hour << 11 | tm.tm_min << 5 | (tm.tm_sec & 0x1f);
	return (uint32_t)v;
}

/*
 * FS_DOSDirEntry (0x34 bytes, ccci_fsd FS_EntryLinuxToDos): attributes,
 * name-complete flag, access and modification time, size
 */
static void dos_entry(const char *p, int complete, unsigned char e[0x34])
{
	struct stat st;

	memset(e, 0, 0x34);
	if (stat(p, &st))
		return;
	e[0xb] = attributes(p);
	e[0xc] = complete ? 1 : 0;
	put_u32(e + 0xe, dos_time(st.st_atim.tv_sec));
	put_u32(e + 0x16, dos_time(st.st_mtim.tv_sec));
	put_u32(e + 0x1c, (uint32_t)st.st_size);
}

/* fnmatch.fnmatchcase on code points */
static int fnmatch_cp(const uint32_t *s, size_t ns, const uint32_t *p, size_t np)
{
	size_t si = 0, pi = 0, star_p = (size_t)-1, star_s = 0;

	while (si < ns) {
		if (pi < np && p[pi] == '*') {
			star_p = ++pi;
			star_s = si;
			continue;
		}
		if (pi < np) {
			size_t adv = 1;
			int ok;

			if (p[pi] == '?') {
				ok = 1;
			} else if (p[pi] == '[') {
				/* the class up to its ']' (one right after [ or [! is literal) */
				size_t j = pi + 1;
				int neg = 0, hit = 0;

				if (j < np && p[j] == '!')
					j++;
				if (j < np && p[j] == ']')
					j++;
				while (j < np && p[j] != ']')
					j++;
				if (j >= np) {
					ok = s[si] == '[';	/* no closing ']': a literal [ */
				} else {
					size_t k = pi + 1;

					if (p[k] == '!') {
						neg = 1;
						k++;
					}
					for (; k < j; k++) {
						if (k + 2 < j && p[k + 1] == '-') {
							if (p[k] <= s[si] && s[si] <= p[k + 2])
								hit = 1;
							k += 2;
						} else if (p[k] == s[si]) {
							hit = 1;
						}
					}
					ok = hit != neg;
					adv = j + 1 - pi;
				}
			} else {
				ok = p[pi] == s[si];
			}
			if (ok) {
				pi += adv;
				si++;
				continue;
			}
		}
		if (star_p == (size_t)-1)
			return 0;
		pi = star_p;
		si = ++star_s;
	}
	while (pi < np && p[pi] == '*')
		pi++;
	return pi == np;
}

/* the next matching entry of search handle h: [ret, entry, name], or 0 */
static int find_scan(int h, struct res *r)
{
	struct file *f = &files[h];
	static uint32_t cp[4096], up[4096];

	while (f->next < f->nnames) {
		const char *n = f->names[f->next++];
		size_t nc = fsname_decode(n, cp, 4096), i, k;
		char *p;
		int a;

		if (!strcmp(n, ".") || !strcmp(n, ".."))
			continue;
		for (i = 0; i < nc; i++)
			up[i] = cp_upper(cp[i]);
		if (!fnmatch_cp(up, nc, f->pat, f->npat))
			continue;
		p = py_join(f->dir, n);
		a = attributes(p);
		if (a < 0 || (f->want & ~a) || (a & f->mask)) {
			free(p);
			continue;
		}
		res_u32(r, h);
		{
			unsigned char e[0x34];

			dos_entry(p, (int64_t)nc < f->maxlen, e);
			res_bytes(r, e, sizeof(e));
		}
		if (f->maxlen) {
			struct buf b = { 0 };

			k = slice_len(nc, f->maxlen);
			for (i = 0; i < k; i++) {
				uint32_t c = cp[i];
				unsigned char x[4];

				if (c >= 0x10000) {
					uint32_t hi = 0xd800 + ((c - 0x10000) >> 10),
						 lo = 0xdc00 + ((c - 0x10000) & 0x3ff);

					x[0] = hi;
					x[1] = hi >> 8;
					x[2] = lo;
					x[3] = lo >> 8;
					buf_add(&b, x, 4);
				} else {
					x[0] = c;
					x[1] = c >> 8;
					buf_add(&b, x, 2);
				}
			}
			buf_add(&b, "\0\0", 2);
			res_bytes(r, b.p, b.len);
			free(b.p);
		} else {
			res_bytes(r, NULL, 0);
		}
		free(p);
		return 1;
	}
	return 0;
}

static const unsigned char zero34[0x34];

/* os.walk: count (files + dirs per directory) and/or total lstat size */
static void walk(const char *d, int64_t *count, int64_t *size)
{
	DIR *dir = opendir(d);
	struct dirent *e;
	char **subs = NULL;
	size_t nsubs = 0, i;

	if (!dir)
		return;
	while ((e = readdir(dir))) {
		char *p;
		struct stat st, lst;

		if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
			continue;
		p = py_join(d, e->d_name);
		if (count)
			(*count)++;
		if (!stat(p, &st) && S_ISDIR(st.st_mode)) {
			/* a directory (a symlink to one is listed, not entered) */
			if (!lstat(p, &lst) && !S_ISLNK(lst.st_mode)) {
				subs = realloc(subs, (nsubs + 1) * sizeof(*subs));
				subs[nsubs++] = p;
				continue;
			}
		} else if (size && !lstat(p, &lst)) {
			*size += lst.st_size;
		}
		free(p);
	}
	closedir(dir);
	for (i = 0; i < nsubs; i++) {
		walk(subs[i], count, size);
		free(subs[i]);
	}
	free(subs);
}

/* shutil.rmtree (no symlink following): 0 or errno */
static int rmtree(const char *p)
{
	DIR *dir;
	struct dirent *e;
	struct stat st;

	if (lstat(p, &st))
		return errno;
	if (S_ISLNK(st.st_mode))
		return -1;		/* "Cannot call rmtree on a symbolic link" */
	dir = opendir(p);
	if (!dir)
		return errno;
	while ((e = readdir(dir))) {
		char *q;
		int r;

		if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
			continue;
		q = py_join(p, e->d_name);
		if (!lstat(q, &st) && S_ISDIR(st.st_mode))
			r = rmtree(q);
		else
			r = unlink(q) ? errno : 0;
		free(q);
		if (r) {
			closedir(dir);
			return r;
		}
	}
	closedir(dir);
	return rmdir(p) ? errno : 0;
}

static void fs_op(uint32_t opc, struct arg *args, int argc, struct res *r)
{
	char *p = NULL, *q = NULL;
	struct file *f;
	int e, h;

	switch (opc) {
	case 0x1001:	/* open */
		ARG(1);
		res_u32(r, fs_open_path(ARG(0), i32(ARG(1))));
		break;
	case 0x1002: {	/* seek */
		int32_t w, off;
		off_t pos;

		ARG(2);
		f = get_file(ARG(0));
		w = i32(ARG(2));
		if (!f) {
			res_u32(r, E_HANDLE);
			break;
		}
		if (w < 0 || w >= 3) {
			res_u32(r, E_PARAM);
			break;
		}
		off = i32(ARG(1));
		pos = lseek(file_fd(f), off, w);
		res_u32(r, pos < 0 ? err_conv(errno) : (int64_t)pos);
		break;
	}
	case 0x1003: {	/* read */
		unsigned char *data;
		int32_t n;
		ssize_t got;

		ARG(1);
		f = get_file(ARG(0));
		if (!f) {
			res_u32(r, E_HANDLE);
			res_u32(r, 0);
			res_bytes(r, NULL, 0);
			break;
		}
		n = i32(ARG(1));
		e = file_fd(f);
		/* os.read() with a negative size: OSError EINVAL */
		data = NULL;
		got = n < 0 ? (errno = EINVAL, -1) : read_up_to(e, n, &data);
		if (got < 0) {
			res_u32(r, err_conv(errno));
			res_u32(r, 0);
			res_bytes(r, NULL, 0);
		} else {
			res_u32(r, 0);
			res_u32(r, got);
			res_bytes(r, data, got);
		}
		free(data);
		break;
	}
	case 0x1004: {	/* write */
		const struct arg *d;
		ssize_t n;

		ARG(2);
		f = get_file(ARG(0));
		if (!f) {
			res_u32(r, E_HANDLE);
			res_u32(r, 0);
			break;
		}
		d = ARG(1);
		n = slice_len(d->len, i32(ARG(2)));
		n = write(file_fd(f), d->p, n);
		if (n < 0) {
			res_u32(r, err_conv(errno));
			res_u32(r, 0);
		} else {
			res_u32(r, 0);
			res_u32(r, n);
		}
		break;
	}
	case 0x1005:	/* close */
		res_u32(r, fs_close_handle(i32(ARG(0))));
		break;
	case 0x1006:	/* close all */
		fs_close_all();
		res_u32(r, 0);
		break;
	case 0x1007:	/* mkdir */
	case 0x1008:	/* rmdir */
		e = fs_path(ARG(0), &p);
		if (e) {
			res_u32(r, e);
			break;
		}
		if (drive_root(p)) { res_u32(r, E_ACCESS); break; }
		q = rstrip_slash(p);
		e = opc == 0x1007 ? mkdir(q, 0770) : rmdir(q);
		res_u32(r, e ? err_conv(errno) : 0);
		break;
	case 0x1009: {	/* size */
		struct stat st;

		f = get_file(ARG(0));
		if (!f) {
			res_u32(r, E_HANDLE);
			res_u32(r, 0);
			break;
		}
		if (fstat(file_fd(f), &st)) {
			res_u32(r, err_conv(errno));
			res_u32(r, 0);
		} else {
			res_u32(r, 0);
			res_u32(r, st.st_size);
		}
		break;
	}
	case 0x100a: {	/* folder size */
		int64_t size = 0;

		ARG(1);
		e = fs_path(ARG(0), &p);
		if (e) {
			res_u32(r, e);
			break;
		}
		if (!is_dir(p)) {
			res_u32(r, E_NOT_FOUND);
			break;
		}
		walk(p, NULL, &size);
		res_u32(r, size);
		break;
	}
	case 0x100b: {	/* rename (new name relative to the file's directory) */
		static uint32_t cp[MAX_PATH * 2];
		struct buf nb = { 0 };
		size_t n, i;
		int colon = 0;

		ARG(1);
		e = fs_path(ARG(0), &p);
		if (e) {
			res_u32(r, e);
			break;
		}
		n = utf16_decode(ARG(1), cp, sizeof(cp) / sizeof(*cp));
		for (i = 0; i < n; i++)
			colon |= cp[i] == ':';
		if (colon) {
			e = fs_path_cp(cp, n, &q);
			if (e) {
				res_u32(r, e);
				break;
			}
		} else {
			/* A relative rename is a basename, never a second path. */
			if (!n || (n <= 2 && cp[0] == '.' && (n == 1 || cp[1] == '.'))) {
				res_u32(r, E_ACCESS);
				break;
			}
			for (i = 0; i < n && cp[i] != '/' && cp[i] != '\\'; ++i) {}
			if (i != n) { res_u32(r, E_ACCESS); break; }
			char *d = py_dirname(p);

			cps_to_utf8(&nb, cp, n);
			buf_add(&nb, "", 1);
			q = py_join(d, (char *)nb.p);
			free(d);
			free(nb.p);
		}
		if (drive_root(p) || drive_root(q)) { res_u32(r, E_ACCESS); break; }
		res_u32(r, rename(p, q) ? err_conv(errno) : 0);
		break;
	}
	case 0x100c:	/* move */
		ARG(2);
		e = fs_path(ARG(0), &p);
		if (!e)
			e = fs_path(ARG(1), &q);
		if (e) {
			res_u32(r, e);
			break;
		}
		if (drive_root(p) || drive_root(q)) { res_u32(r, E_ACCESS); break; }
		res_u32(r, rename(p, q) ? err_conv(errno) : 0);
		break;
	case 0x100d: {	/* count */
		DIR *d;
		struct dirent *de;
		int64_t n = 0;

		ARG(1);
		e = fs_path(ARG(0), &p);
		if (e) {
			res_u32(r, e);
			break;
		}
		d = opendir(p);
		if (!d) {
			res_u32(r, err_conv(errno));
			break;
		}
		while ((de = readdir(d)))
			n += strcmp(de->d_name, ".") && strcmp(de->d_name, "..");
		closedir(d);
		res_u32(r, n);
		break;
	}
	case 0x100e: {	/* disk info */
		unsigned char info[0x54] = { 0 };
		struct statvfs st;

		fs_path_cp((uint32_t[]){ 'Z', ':', '\\' }, 3, &p);
		if (statvfs(p, &st)) {
			res_u32(r, err_conv(errno));
			res_bytes(r, info, sizeof(info));
			break;
		}
		put_u32(info + 0x30, 0x200);
		put_u32(info + 0x34, st.f_bsize >> 9);
		put_u32(info + 0x38, st.f_blocks);
		put_u32(info + 0x3c, 0);
		put_u32(info + 0x40, 0x200);
		res_u32(r, 0);
		res_bytes(r, info, sizeof(info));
		break;
	}
	case 0x100f:	/* delete */
		e = fs_path(ARG(0), &p);
		if (e) {
			res_u32(r, e);
			break;
		}
		res_u32(r, unlink(p) ? err_conv(errno) : 0);
		break;
	case 0x1010: {	/* attributes */
		struct stat st;

		e = fs_path(ARG(0), &p);
		if (e) {
			res_u32(r, e);
			break;
		}
		if (stat(p, &st)) {
			res_u32(r, err_conv(errno));
			break;
		}
		res_u32(r, (access(p, W_OK) ? 1 : 0) | (S_ISDIR(st.st_mode) ? 0x10 : 0));
		break;
	}
	case 0x1011: {	/* open with a hint */
		unsigned char hint[8] = { 0 };

		ARG(1);
		h = fs_open_path(ARG(0), i32(ARG(1)));
		if (argc > 2)
			memcpy(hint, args[2].p, args[2].len < 8 ? args[2].len : 8);
		res_u32(r, h);
		res_bytes(r, hint, 8);
		break;
	}
	case 0x1012: {	/* find first */
		static uint32_t cp[MAX_PATH * 2];
		DIR *d;
		struct dirent *de;
		char *dir, *pat;
		const char *slash;
		struct file *s;
		size_t n, i;

		ARG(2);
		e = fs_path(ARG(0), &p);
		if (e) {
			res_u32(r, e);
			res_bytes(r, zero34, sizeof(zero34));
			res_bytes(r, NULL, 0);
			break;
		}
		/* os.path.split */
		slash = strrchr(p, '/');
		pat = strdup(slash ? slash + 1 : p);
		dir = py_dirname(p);
		d = opendir(dir);
		if (!d) {
			res_u32(r, err_conv(errno));
			res_bytes(r, zero34, sizeof(zero34));
			res_bytes(r, NULL, 0);
			free(pat);
			free(dir);
			break;
		}
		h = free_handle();
		if (!h) {
			closedir(d);
			res_u32(r, E_TOO_MANY);
			res_bytes(r, zero34, sizeof(zero34));
			res_bytes(r, NULL, 0);
			free(pat);
			free(dir);
			break;
		}
		/* attr[0], attr_mask[0], i32(maxlen): after the listing, like Python */
		if (!args[1].len || !args[2].len || (argc > 3 && args[3].len < 4)) {
			closedir(d);
			free(pat);
			free(dir);
			bad_args(!args[1].len || !args[2].len ? "index out of range"
							     : "unpack requires a buffer of 4 bytes");
		}
		s = &files[h];
		memset(s, 0, sizeof(*s));
		s->want = args[1].p[0];
		s->mask = args[2].p[0];
		s->maxlen = argc > 3 ? (int32_t)get_u32(args[3].p) : 0;
		while ((de = readdir(d))) {
			if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
				continue;
			s->names = realloc(s->names, (s->nnames + 1) * sizeof(*s->names));
			s->names[s->nnames++] = strdup(de->d_name);
		}
		closedir(d);
		n = fsname_decode(pat, cp, sizeof(cp) / sizeof(*cp));
		for (i = 0; i < n; i++)
			s->pat[i] = cp_upper(cp[i]);
		s->npat = n;
		free(pat);
		s->used = 1;
		s->fd = -1;
		s->dir = dir;
		s->path = p;
		p = NULL;
		if (!find_scan(h, r)) {
			release(h);
			res_clear(r);
			res_u32(r, E_NO_MORE);
			res_bytes(r, zero34, sizeof(zero34));
			res_bytes(r, NULL, 0);
		}
		break;
	}
	case 0x1013:	/* find next */
		f = get_file(ARG(0));
		if (!f || f->fd >= 0) {
			res_u32(r, E_HANDLE);
			res_bytes(r, zero34, sizeof(zero34));
			res_bytes(r, NULL, 0);
			break;
		}
		if (argc > 1)
			f->maxlen = i32(&args[1]);
		if (!find_scan(i32(ARG(0)), r)) {
			res_u32(r, E_NO_MORE);
			res_bytes(r, zero34, sizeof(zero34));
			res_bytes(r, NULL, 0);
			break;
		}
		r->items[0].len = 0;
		buf_u32(&r->items[0], 0);
		break;
	case 0x1014:	/* find close */
		f = get_file(ARG(0));
		if (!f || f->fd >= 0) {
			res_u32(r, E_HANDLE);
			break;
		}
		release(i32(ARG(0)));
		res_u32(r, 0);
		break;
	case 0x1015:	/* LockFAT */
	case 0x1019:	/* ClearDiskFlag */
	case 0x101c:	/* SetDiskFlag */
		res_u32(r, 0);
		break;
	case 0x1016:	/* UnlockAll */
		res_u32(r, 1);
		break;
	case 0x1017:	/* Shutdown */
		fs_close_all();
		break;
	case 0x1018: {	/* xdelete */
		int64_t n = 0;

		ARG(1);
		e = fs_path(ARG(0), &p);
		if (e) {
			res_u32(r, e);
			break;
		}
		if (drive_root(p)) { res_u32(r, E_ACCESS); break; }
		if (is_dir(p)) {
			walk(p, &n, NULL);
			e = rmtree(p);
			if (e) {
				res_u32(r, e > 0 ? err_conv(e) : E_GENERIC);
				break;
			}
		} else {
			if (unlink(p)) {
				res_u32(r, err_conv(errno));
				break;
			}
			n = 1;
		}
		res_u32(r, n);
		break;
	}
	case 0x101a:	/* get drive */
		res_u32(r, i32(ARG(0)) == 4 ? 'Z' : E_PARAM);
		break;
	case 0x101b:	/* cluster size */
		res_u32(r, 0x200);
		break;
	case 0x1021:	/* Restore (from the binary NVRAM backup): not kept on Arch */
		res_u32(r, E_NOT_FOUND);
		break;
	case 0x1022: {	/* compound read: open, size, seek, read, close */
		uint32_t pr[10] = { 0 }, step;
		int64_t size = 0, count = 0;
		unsigned char *data = NULL, res0[8];
		int fd, err = 0;
		size_t i;

		ARG(1);
		for (i = 0; i < 40 && i < args[1].len; i++)
			((unsigned char *)pr)[i] = args[1].p[i];
		for (i = 0; i < 10; i++)
			pr[i] = get_u32((unsigned char *)&pr[i]);
		if (!(pr[0] & 1)) {
			step = 0;
			err = -7;
			goto cr_out;
		}
		h = fs_open_path(ARG(0), pr[3]);
		if (h < 0) {
			step = 0;
			err = h;
			goto cr_out;
		}
		fd = files[h].fd;
		step = 1;
		if (pr[0] & 2) {
			struct stat st;

			if (fstat(fd, &st)) {
				err = err_conv(errno);
				fs_close_handle(h);
				goto cr_out;
			}
			size = st.st_size;
			step = 3;
		}
		if (pr[0] & 4) {
			if (lseek(fd, (int32_t)pr[5], pr[6] < 3 ? (int)pr[6] : 0) < 0) {
				err = err_conv(errno);
				fs_close_handle(h);
				goto cr_out;
			}
			step |= 4;
		}
		if (pr[0] & 8) {
			ssize_t got = read_up_to(fd, pr[8], &data);

			if (got < 0) {
				err = err_conv(errno);
				fs_close_handle(h);
				goto cr_out;
			}
			count = got;
			step |= 8;
		}
		if (!(pr[0] & 0x10)) {
			fs_close_handle(h);
			err = -6;
			goto cr_out;
		}
		e = fs_close_handle(h);
		if (e < 0)
			err = e;
		else
			step |= 0x10;
cr_out:
		put_u32(res0, step);
		put_u32(res0 + 4, err);
		res_bytes(r, res0, 8);
		res_u32(r, size);
		res_u32(r, count);
		res_bytes(r, data, count);
		free(data);
		break;
	}
	case 0x1023:	/* BinRegionAccess */
		res_u32(r, E_PARAM);
		break;
	case 0x1024: {	/* compound write: open, seek, write, close */
		uint32_t pr[10] = { 0 }, step = 0;
		int64_t written = 0;
		unsigned char res0[8];
		const struct arg *d = argc > 2 ? &args[2] : &(struct arg){ NULL, 0 };
		int fd, err = 0;
		size_t i;

		ARG(1);
		for (i = 0; i < 40 && i < args[1].len; i++)
			((unsigned char *)pr)[i] = args[1].p[i];
		for (i = 0; i < 10; i++)
			pr[i] = get_u32((unsigned char *)&pr[i]);
		h = fs_open_path(ARG(0), pr[3]);
		if (h < 0) {
			err = h;
			goto cw_out;
		}
		fd = files[h].fd;
		step = 1;
		if (pr[0] & 4) {
			if (lseek(fd, (int32_t)pr[4], pr[5] < 3 ? (int)pr[5] : 0) < 0) {
				err = err_conv(errno);
				fs_close_handle(h);
				goto cw_out;
			}
			step |= 4;
		}
		if (pr[0] & 0x20) {
			ssize_t n = write(fd, d->p, slice_len(d->len, pr[7]));

			if (n < 0) {
				err = err_conv(errno);
				fs_close_handle(h);
				goto cw_out;
			}
			written = n;
			step |= 0x20;
		}
		e = fs_close_handle(h);
		step |= 0x10;
		err = e >= 0 ? 0 : e;
cw_out:
		put_u32(res0, step);
		put_u32(res0 + 4, err);
		res_bytes(r, res0, 8);
		res_u32(r, written);
		res_u32(r, 0);
		break;
	}
	case 0x1025: {	/* file detail */
		unsigned char t[24] = { 0 };
		struct stat st;
		int64_t v[3];
		int i;

		e = fs_path(ARG(0), &p);
		if (e) {
			res_u32(r, e);
			res_bytes(r, t, sizeof(t));
			break;
		}
		if (stat(p, &st)) {
			res_u32(r, err_conv(errno));
			res_bytes(r, t, sizeof(t));
			break;
		}
		/* int() of the float times: toward zero */
		v[0] = st.st_mtim.tv_sec + (st.st_mtim.tv_sec < 0 && st.st_mtim.tv_nsec);
		v[1] = st.st_atim.tv_sec + (st.st_atim.tv_sec < 0 && st.st_atim.tv_nsec);
		v[2] = st.st_ctim.tv_sec + (st.st_ctim.tv_sec < 0 && st.st_ctim.tv_nsec);
		for (i = 0; i < 3; i++) {
			put_u32(t + 8 * i, (uint64_t)v[i]);
			put_u32(t + 8 * i + 4, (uint64_t)v[i] >> 32);
		}
		res_u32(r, 0);
		res_bytes(r, t, sizeof(t));
		break;
	}
	default:
		r->n = -1;
	}
	free(p);
	free(q);
}

static void fs_error_res(uint32_t opc, struct res *r)
{
	int n = nres(opc), i;

	res_clear(r);
	if (!n)
		return;
	res_u32(r, E_PARAM);
	for (i = 1; i < n; i++)
		res_bytes(r, NULL, 0);
}

/* the reply packets of one FS request (chunked) into out[], count returned */
static int fs_reply(uint32_t slot, uint32_t opc, const struct res *r, struct buf **out)
{
	struct buf stream = { 0 }, chunk = { 0 };
	int n = 0;
	size_t i;

	buf_u32(&stream, r->n);
	lv_pack(&stream, r);
	for (i = 0; i < stream.len; i += CHUNK) {
		size_t len = stream.len - i < CHUNK ? stream.len - i : CHUNK;
		int last = i + CHUNK >= stream.len;

		chunk.len = 0;
		buf_u32(&chunk, opc | 0xffff0000);
		buf_add(&chunk, stream.p + i, len);
		*out = realloc(*out, (n + 1) * sizeof(**out));
		if (!*out) exit(1);
		(*out)[n] = (struct buf){ 0 };
		make_pkt(&(*out)[n], last ? 0 : MORE, slot, chunk.p, chunk.len);
		n++;
	}
	free(stream.p);
	free(chunk.p);
	return n;
}

/* one packet from the MD: the reply packets (count returned) */
static int fs_packet(const unsigned char *pkt, size_t len, struct buf **out)
{
	static struct res r;
	uint32_t d0 = get_u32(pkt), slot = get_u32(pkt + 12), opc, argc;
	struct pending **pp, *pe = NULL;
	struct buf body = { 0 };
	struct arg *args;
	const char *msg;
	jmp_buf jb;
	int n, i;

	if (len < 20 || len > FS_PKT_MAX) { ++fs_errors; return 0; }
	unsigned active = 0;
	for (pp = &pending; *pp; pp = &(*pp)->next, ++active)
		if ((*pp)->slot == slot) {
			pe = *pp;
			*pp = pe->next;
			break;
		}
	if (active >= MAX_PENDING && !pe) { ++fs_errors; return 0; }
	if (pe) {
		if (pe->body.len + len - 20 > MAX_REQUEST ||
		    get_u32(pe->body.p) != get_u32(pkt + 16)) {
			free(pe->body.p);
			free(pe);
			++fs_errors;
			return 0;
		}
		/* the op word is repeated */
		body = pe->body;
		free(pe);
		if (len - 16 > 4)
			buf_add(&body, pkt + 20, len - 20);
	} else {
		buf_add(&body, pkt + 16, len - 16);
	}
	if (d0 & MORE) {
		pe = calloc(1, sizeof(*pe));
		if (!pe) exit(1);
		pe->slot = slot;
		pe->body = body;
		pe->next = pending;
		pending = pe;
		return 0;
	}
	if (body.len < 8) {
		fs_errors++;
		free(body.p);
		return 0;
	}
	opc = get_u32(body.p);
	argc = get_u32(body.p + 4);
	res_clear(&r);
	args = lv_parse(body.p, body.len, argc, 8, &n, &msg);
	if (!args) {
		fs_errors++;
		fs_error_res(opc, &r);
	} else {
		bad_jmp = &jb;
		if (setjmp(jb)) {
			fs_errors++;
			fs_error_res(opc, &r);
		} else {
			fs_op(opc, args, n, &r);
			if (r.n < 0) {
				res_clear(&r);
				fs_errors++;
				res_u32(&r, E_PARAM);
			}

		}
		free(args);
	}
	n = fs_reply(slot, opc, &r, out);
	for (i = 0; i < r.n; i++)
		r.items[i].len = 0;
	free(body.p);
	return n;
}
static int read_state(int fd, char *s, size_t size)
{
	ssize_t n = TEMP_FAILURE_RETRY(pread(fd, s, size - 1, 0));
	char *p;

	if (n <= 0)
		return n;
	s[n] = 0;
	while (n && strchr(" \t\r\n", s[n - 1]))
		s[--n] = 0;
	for (p = s; *p && strchr(" \t\r\n", *p); p++)
		;
	memmove(s, p, strlen(p) + 1);
	return n;
}

/* Copy only regular files from previously mounted volumes. No symlinks or
 * special files are imported. The original volumes are never RPC targets. */
static int copy_regular(int src, int to, const char *name)
{
	struct stat st;
	if (fstat(src, &st) < 0 || !S_ISREG(st.st_mode)) { close(src); return -1; }
	int dst = openat(to, name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (dst < 0) { close(src); return -1; }
	char buffer[16384];
	ssize_t n;
	while ((n = TEMP_FAILURE_RETRY(read(src, buffer, sizeof(buffer)))) > 0) {
		ssize_t done = 0;
		while (done < n) {
			ssize_t w = TEMP_FAILURE_RETRY(write(dst, buffer + done, n - done));
			if (w <= 0) { n = -1; break; }
			done += w;
		}
		if (n < 0) break;
	}
	close(src);
	int result = close(dst);
	if (result || n < 0) { unlinkat(to, name, 0); return -1; }
	return 0;
}

#define DIR_FLAGS (O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW)

static int copy_tree(int src, int dst, unsigned depth, unsigned *count, unsigned *skipped)
{
	if (depth > MAX_DEPTH) { close(src); errno = ELOOP; return -1; }
	DIR *dir = fdopendir(src);
	if (!dir) { close(src); return -1; }
	int result = 0;
	for (;;) {
		errno = 0;
		struct dirent *entry = readdir(dir);
		if (!entry) { if (errno) result = -1; break; }
		const char *name = entry->d_name;
		if (!strcmp(name, ".") || !strcmp(name, "..") || !strcmp(name, "lost+found")) continue;
		struct stat st;
		if (fstatat(src, name, &st, AT_SYMLINK_NOFOLLOW)) {
			if (skipped && errno == EACCES) { ++*skipped; continue; }
			result = -1;
			break;
		}
		if (!S_ISDIR(st.st_mode) && !S_ISREG(st.st_mode))
			continue;

		int flags = S_ISDIR(st.st_mode) ? DIR_FLAGS :
			O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK;
		int source = openat(src, name, flags);
		if (source < 0) {
			if (skipped && errno == EACCES) { ++*skipped; continue; }
			result = -1;
			break;
		}
		if (S_ISDIR(st.st_mode)) {
			int dest = mkdirat(dst, name, 0700) ? -1 : openat(dst, name, DIR_FLAGS);
			if (dest < 0) { close(source); result = -1; break; }
			result = copy_tree(source, dest, depth + 1, count, skipped);
			close(dest);
			if (result) break;
		} else {
			if (copy_regular(source, dst, name)) { result = -1; break; }
			++*count;
		}
	}
	closedir(dir);
	return result;
}

static int seed_volumes(void)
{
	for (int i = 0; volumes[i].letter; ++i) {
		const struct volume *vol = volumes + i;
		unsigned files_copied = 0;
		unsigned skipped = 0;
		errno = 0;
		char *path = py_join(root, vol->letter);
		int rc = mkdir(path, 0700);
		int dest = rc ? -1 : open(path, DIR_FLAGS);
		free(path);
		if (dest < 0) {
			int saved_errno = errno;
			ERROR("Could not create scratch drive %s: errno=%d",
			      vol->letter, saved_errno);
			errno = saved_errno;
			return -1;
		}
		if (vol->source) {
			int src = open(vol->source, DIR_FLAGS);
			/* S contains AP configuration alongside modem files. Match the
			 * service's read access and publish only readable entries.
			 */
			if (src >= 0)
				rc = copy_tree(src, dest, 0, &files_copied,
					       *vol->letter == 'S' ? &skipped : NULL);
			else if (errno != ENOENT) rc = -1;
		}
		close(dest);
		if (rc || (*vol->letter == 'Z' && !files_copied)) {
			int saved_errno = rc ? (errno ? errno : EIO) : ENODATA;
			ERROR("Could not prepare drive %s, refusing incomplete snapshot: errno=%d",
			      vol->letter, saved_errno);
			errno = saved_errno;
			return -1;
		}
		if (skipped)
			INFO("Skipped %u unreadable source entries on modem drive S", skipped);
	}
	return 0;
}

/* Device nodes and the modem state attribute can appear after post-fs has
 * started this oneshot service. Retry the missing opens together so the total
 * wait stays bounded and already-open CCCI ports retain queued HS1 packets. */
static int open_startup_nodes(int *fs, int *rpc, int *state,
			      const char *fs_path, const char *rpc_path,
			      const char *state_path)
{
	int fs_errno = 0, rpc_errno = 0, state_errno = 0;
	int retryable = 1;
	unsigned attempt;

	for (attempt = 0; attempt < STARTUP_RETRIES; ++attempt) {
		if (*fs < 0) {
			*fs = open(fs_path, O_RDWR | O_CLOEXEC | O_NONBLOCK);
			if (*fs < 0) fs_errno = errno;
		}
		if (*rpc < 0) {
			*rpc = open(rpc_path, O_RDWR | O_CLOEXEC | O_NONBLOCK);
			if (*rpc < 0) rpc_errno = errno;
		}
		if (*state < 0) {
			*state = open(state_path, O_RDONLY | O_CLOEXEC);
			if (*state < 0) state_errno = errno;
		}
		if (*fs >= 0 && *rpc >= 0 && *state >= 0) {
			if (attempt)
				INFO("modem nodes became available after %u retries", attempt);
			return 0;
		}
		retryable = (*fs >= 0 || fs_errno == ENOENT || fs_errno == ENODEV ||
			     fs_errno == EAGAIN || fs_errno == EINTR || fs_errno == EBUSY) &&
			    (*rpc >= 0 || rpc_errno == ENOENT || rpc_errno == ENODEV ||
			     rpc_errno == EAGAIN || rpc_errno == EINTR || rpc_errno == EBUSY) &&
			    (*state >= 0 || state_errno == ENOENT || state_errno == ENODEV ||
			     state_errno == EAGAIN || state_errno == EINTR || state_errno == EBUSY);
		if (!retryable || attempt + 1 == STARTUP_RETRIES)
			break;
		if (attempt + 1 < STARTUP_RETRIES)
			usleep(STARTUP_RETRY_US);
	}
	if (*fs < 0) ERROR("Cannot open CCCI FS port after %u attempts: errno=%d",
			     attempt + 1, fs_errno);
	if (*rpc < 0) ERROR("Cannot open CCCI RPC port after %u attempts: errno=%d",
			     attempt + 1, rpc_errno);
	if (*state < 0) ERROR("Cannot open modem state after %u attempts: errno=%d",
			     attempt + 1, state_errno);
	return -1;
}

static void reset_session(void)
{
	fs_close_all();
	while (pending) {
		struct pending *p = pending;
		pending = p->next;
		free(p->body.p);
		free(p);
	}
}

static int send_packet(int fd, const struct buf *packet)
{
	for (int i = 0; i < 100; ++i) {
		ssize_t n = TEMP_FAILURE_RETRY(write(fd, packet->p, packet->len));
		if (n >= 0) return (size_t)n == packet->len ? 0 : -1;
		if (errno != EAGAIN) break;
		usleep(2000);
	}
	return -1;
}

static int serve(int fs, int rpc, int state_fd)
{
	unsigned char pkt[65536];
	struct pollfd fds[] = {
		{ .fd = fs, .events = POLLIN }, { .fd = rpc, .events = POLLIN },
		{ .fd = state_fd, .events = POLLPRI | POLLERR },
	};
	unsigned requests[2] = { 0 }, failures = 0;
	char state[32] = "";
	for (;;) {
		if (!state[0] || fds[2].revents) {
			char next[sizeof(state)];
			int len = read_state(state_fd, next, sizeof(next));
			if (len <= 0) {
				ERROR("Cannot read modem state: errno=%d", len < 0 ? errno : ENODATA);
				return -1;
			}
			if (strcmp(state, next)) {
				INFO("state=%s fs=%u rpc=%u missing=%u fs_errors=%u rpc_errors=%u tx_errors=%u",
				     next, requests[0], requests[1], fs_missing, fs_errors, rpc_errors, failures);
#ifdef __ANDROID__
				__android_log_buf_print(LOG_ID_RADIO, ANDROID_LOG_INFO, "nashc-modem",
							"state=%s fs=%u rpc=%u missing=%u fs_errors=%u rpc_errors=%u tx_errors=%u",
							next, requests[0], requests[1], fs_missing, fs_errors,
							rpc_errors, failures);
#endif
				rpc_dump_trace(next);
				if (!strcmp(next, "off") || !strcmp(next, "booting") || !strcmp(next, "exception"))
					reset_session();
				snprintf(state, sizeof(state), "%s", next);
			}
		}
		if (TEMP_FAILURE_RETRY(poll(fds, 3, -1)) < 0) {
			ERROR("Cannot poll modem channels: errno=%d", errno);
			return -1;
		}
		if (fds[2].revents & (POLLHUP | POLLNVAL)) {
			ERROR("Modem state poll failed: events=%#x", (unsigned)fds[2].revents);
			return -1;
		}
		if (fds[2].revents) continue;
		for (int k = 0; k < 2; ++k) {
			if (fds[k].revents & (POLLERR | POLLHUP | POLLNVAL)) return 0;
			if (!(fds[k].revents & POLLIN)) continue;
			ssize_t len = TEMP_FAILURE_RETRY(read(fds[k].fd, pkt, sizeof(pkt)));
			if (len < 0 && errno == EAGAIN) continue;
			if (len <= 0) {
				ERROR("Cannot read CCCI %s: errno=%d", k ? "RPC" : "FS",
				      len < 0 ? errno : ENODATA);
				return -1;
			}
			if (len < 20 || get_u32(pkt + 4) != (uint32_t)len) {
				if (!k) ++fs_errors;
				else ++rpc_errors;
				continue;
			}
			++requests[k];
			if (requests[k] == 1) INFO("first %s request", k ? "RPC" : "FS");
			struct buf *replies = NULL, one = { 0 };
			int n;
			if (!k) n = fs_packet(pkt, len, &replies);
			else {
				rpc_packet(pkt, len, &one);
				replies = &one;
				n = one.len ? 1 : 0;
			}
			for (int i = 0; i < n; ++i) {
				if (send_packet(fds[k].fd, &replies[i]) && ++failures <= 3)
					ERROR("CCCI reply failed on %s: %d", k ? "RPC" : "FS", errno);
				free(replies[i].p);
			}
			if (!k) free(replies);
		}
	}
}

#ifndef NASHC_MODEM_TEST
int main(void)
{
	umask(0077);
	struct statfs mount_info;
	struct stat base, parent;
	if (statfs(SCRATCH, &mount_info) || mount_info.f_type != TMPFS_MAGIC ||
	    stat(SCRATCH, &base) || stat("/mnt/vendor", &parent) || base.st_dev == parent.st_dev ||
	    base.st_uid != geteuid() || (base.st_mode & 0077)) {
		ERROR("No private modem tmpfs, stopping");
		return 1;
	}
	int fs = -1, rpc = -1, state = -1;
	if (open_startup_nodes(&fs, &rpc, &state, "/dev/ccci_fs",
				"/dev/ccci_rpc", SYS "/state")) {
		if (fs >= 0) close(fs);
		if (rpc >= 0) close(rpc);
		if (state >= 0) close(state);
		return 1;
	}
	char tmp[] = SCRATCH "/session.XXXXXX";
	root = mkdtemp(tmp);
	if (!root) {
		ERROR("Cannot create modem scratch session: errno=%d", errno);
		close(fs);
		close(rpc);
		close(state);
		return 1;
	}
	int rc = seed_volumes();
	if (rc) ERROR("Modem calibration snapshot failed: errno=%d", errno);
	if (!rc) rc = serve(fs, rpc, state);
	reset_session();
	close(fs);
	close(rpc);
	close(state);
	rmtree(root);
	return rc ? 1 : 0;
}
#endif
