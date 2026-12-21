#define _GNU_SOURCE
#ifndef BQ_BUILD
#define BQ_BUILD 0
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <dirent.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/klog.h>
#include <sys/utsname.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/vfs.h>
#include <sys/select.h>
#include <sys/reboot.h>
#include <sys/wait.h>
#include <termios.h>
#include <linux/fs.h>
#include <linux/fb.h>
#include <linux/loop.h>
#include <stdint.h>
#include <time.h>
#include <signal.h>
#include <sys/socket.h>
#include <net/if.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include "font8x16.h"

/* fix3d: UDC 名字是运行时枚举出来的（这块板子上是 a600000.usb，不是 dwc3） */
static char bq_udc_state_path[128];
static char bq_udc_speed_path[128];
static char bq_udc_func_path[128];
static int  bq_bind_r = -999;
static int  bq_bind_errno = -999;

typedef uint32_t u32;

#define FB_W	1440
#define FB_H	3040
#define FB_PIX	((size_t)FB_W * FB_H)
#define FB_BYTES	(FB_PIX * 4)
#define FB_TEXT_SCALE	2
#define FB_COLS	(FB_W / (8 * FB_TEXT_SCALE))
#define FB_ROWS	(FB_H / (16 * FB_TEXT_SCALE))

static int usb_fd = -1;
static int out_fd = 1;
/* v164: 非 0 时 out() 一个字节都不往 tty 写，只画屏 */
static int g_no_console;
static char g_udc[128];
static int g_kid = -1;   /* v190: 不下线的画手 */
static int g_ttygs0 = -1;

static const char * __attribute__((unused)) log_start(const char *buf)
{
	static const char *keys[] = {
		"dwc3", "gcc-sm8150", "cmd-db", "rpmh", "a600000",
	};
	const char *best = NULL;
	unsigned int i;

	for (i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
		const char *p = strcasestr(buf, keys[i]);

		if (p && (!best || p < best))
			best = p;
	}
	return best;
}

static void out(const char *fmt, ...)
{
	char buf[2048];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	/* v164: 一旦允许往 tty 里写，init 就可能永远堵在里面 ——
	 * 写 ttyGS0 时如果主机不读 IN 端点，write() 永远不返回，
	 * 表现就是"屏幕定格在某个阶段色 + 几秒后复位"。
	 * 这个内核里 init 的所有输出一律只走 framebuffer。
	 */
	if (n > 0 && !g_no_console) {
		write(out_fd, buf, n);
		if (out_fd != 1)
			write(1, buf, n);
	}
}

static void wr(const char *path, const char *val)
{
	/* v289: 必须带 O_CREAT|O_TRUNC。原来只有 O_WRONLY，
	 * 目标文件不存在时永远是 ENOENT（/tmp/gov 就栽在这上面）。 */
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);

	if (fd < 0) {
		out("write %s: %s\n", path, strerror(errno));
		return;
	}
	if (write(fd, val, strlen(val)) < 0)
		out("write %s: %s\n", path, strerror(errno));
	close(fd);
}

static void wf(const char *path, const char *fmt, ...)
{
	char val[256];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(val, sizeof(val), fmt, ap);
	va_end(ap);
	wr(path, val);
}

static char g_gtrace[768];
static unsigned int g_glen;

static void gt(const char *fmt, ...)
{
	va_list ap;
	int n;

	if (g_glen + 1 >= sizeof(g_gtrace))
		return;
	va_start(ap, fmt);
	n = vsnprintf(g_gtrace + g_glen, sizeof(g_gtrace) - g_glen, fmt, ap);
	va_end(ap);
	if (n > 0)
		g_glen += (unsigned int)n;
	if (g_glen >= sizeof(g_gtrace))
		g_glen = sizeof(g_gtrace) - 1;
}

static int mkd(const char *path)
{
	if (mkdir(path, 0755) == 0)
		return 0;
	return errno == EEXIST ? 0 : -errno;
}


#define GD "/sys/kernel/config/usb_gadget/g1"

/* v78：不依赖任何内核定时器的忙等。usleep/nanosleep 走 hrtimer，
 * 一旦时钟中断不进来就永远不返回，会把"没时钟"伪装成"卡死"。
 */
static void busy_ms(int ms)
{
	struct timespec t0, t;
	long long end;
	unsigned long guard = 0;

	clock_gettime(CLOCK_MONOTONIC, &t0);
	end = (long long)t0.tv_sec * 1000 + t0.tv_nsec / 1000000 + ms;
	do {
		clock_gettime(CLOCK_MONOTONIC, &t);
		/* v166: CLOCK_MONOTONIC 在这颗核上不前进（实测），
		 * 没有这个上限，busy_ms 就是死循环。
		 */
		if (++guard > 50000000UL)
			break;
	} while ((long long)t.tv_sec * 1000 + t.tv_nsec / 1000000 < end);
}

/* v168: 直接读 /proc/uptime（内核 ktime_get_boottime，不走 vDSO）。
 * 用来判定"内核时间也冻住"还是"只有用户态 CLOCK_MONOTONIC 冻住"。
 */
static void rd_uptime(char *buf, int n)
{
	int fd, r;

	buf[0] = '?';
	buf[1] = 0;
	fd = open("/proc/uptime", O_RDONLY);
	if (fd < 0)
		return;
	r = read(fd, buf, n - 1);
	if (r > 0) {
		buf[r] = 0;
		while (r > 0 && (buf[r - 1] == '\n' || buf[r - 1] == ' '))
			buf[--r] = 0;
	}
	close(fd);
}


/* v170: 从 /proc 文件里挑出含 key 的行，最多 6 行，拼到 out 里 */
static int rd_filter(const char *path, char *o, int osz, const char *key)
{
	static char buf[8192];
	int fd, r, used = 0, lines = 0;
	char *p, *e;

	if (osz < 8)
		return 0;
	fd = open(path, O_RDONLY);
	if (fd < 0)
		return 0;
	r = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (r <= 0)
		return 0;
	buf[r] = 0;
	for (p = buf; p && *p && lines < 6 && used < osz - 200;) {
		e = strchr(p, 10);
		if (e)
			*e = 0;
		if (strstr(p, key)) {
			int l = snprintf(o + used, osz - used, "%s\n", p);
			if (l > 0)
				used += l;
			lines++;
		}
		if (!e)
			break;
		p = e + 1;
	}
	return used;
}


/* v175: /proc/interrupts 一行太长（每 CPU 一列 + chip + 类型 + 名字），
 * 90 列屏会把名字挤掉 —— 之前 v171/v174 抽出来的"名字"其实是最右边
 * 那个 CPU 的计数，等于一直在读错字段。这里一次性把每行拆干净：
 *   "irq<标签> s=<所有 CPU 合计> <名字>"
 * 名字取行尾最后一个"含非数字字符"的字段（chip/类型都是非数字，会依次覆盖）。
 * 末尾再给一行真正的总计数 isum（逐位相加那个 v173 的写法是错的）。
 */
static int __attribute__((unused)) irq_scan(char *o, int osz)
{
	static char buf[16384];
	int fd, r, used = 0, nlines = 0;
	char *p, *e;
	unsigned long long total = 0;

	fd = open("/proc/interrupts", O_RDONLY);
	if (fd < 0)
		return 0;
	r = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (r <= 0)
		return 0;
	buf[r] = 0;

	for (p = buf; p && *p && used < osz - 200;) {
		char label[16], name[24];
		char *colon, *q, *t;
		unsigned long long sum = 0;
		int ni = 0, l = 0;

		e = strchr(p, 10);
		if (e)
			*e = 0;
		colon = strchr(p, 58);
		if (!colon) {
			if (!e)
				break;
			p = e + 1;
			continue;
		}
		for (q = p; q < colon && l < (int)sizeof(label) - 1; q++)
			if (*q != 32)
				label[l++] = *q;
		label[l] = 0;

		q = colon + 1;
		while (*q && ni < 16) {
			unsigned long long v = 0;

			while (*q == 32)
				q++;
			if (*q < 48 || *q > 57)
				break;
			while (*q >= 48 && *q <= 57) {
				v = v * 10ULL + (unsigned long long)(*q - 48);
				q++;
			}
			sum += v;
			ni++;
		}

		name[0] = 0;
		t = q;
		while (*t) {
			char *tok, *end;
			int alldig = 1, k;

			while (*t == 32)
				t++;
			if (!*t)
				break;
			tok = t;
			while (*t && *t != 32)
				t++;
			end = t;
			{
				char *u;

				for (u = tok; u < end; u++)
					if (*u < 48 || *u > 57)
						alldig = 0;
			}
			if (!alldig) {
				k = (int)(end - tok);
				if (k > 16)
					k = 16;
				memcpy(name, tok, k);
				name[k] = 0;
			}
		}
		if (!name[0])
			snprintf(name, sizeof(name), "?");

		total += sum;
		nlines++;
		used += snprintf(o + used, osz - used, "irq%s s=%llu %s\n",
				 label, sum, name);
		if (!e)
			break;
		p = e + 1;
	}
	used += snprintf(o + used, osz - used, "isum=%llu lines=%d\n",
			 total, nlines);
	return used;
}

/* v177: 通用小读手 —— 只读一个文件，取第一行。
 * 失败时把 errno / 返回码直接写在屏上，不吞。
 */
static void spin_loop(int n)
{
	volatile int i;

	for (i = 0; i < n; i++)
		;
}

/* v181: 一次读整个文件（/proc/bqtime 现在给两行） */
static int bqread_all(const char *path, char *o, int osz)
{
	int fd, r, e;

	fd = open(path, O_RDONLY);
	if (fd < 0)
		return -errno;
	r = read(fd, o, osz - 1);
	e = errno;
	close(fd);
	if (r <= 0)
		return r < 0 ? -e : 0;
	o[r] = 0;
	return r;
}

static int rd_file(const char *path, char *buf, int n);
static unsigned long irq_count_dwc3(void);

/* v187: 心跳。两套钟各记一遍：
 *   ms = 用户态 clock_gettime(CLOCK_MONOTONIC)，走内核 timekeeping；
 *   j  = /proc/bqtime 里的 jiffies。
 * 两个同步前进 = tick 真的在跑；只有 ms 动而 j 不动 = 中断还是没进来。
 * 用 usleep（hrtimer）而不是忙等，顺便验证能睡。
 */
static void heartbeat(int row0, int n, int ms)
{	struct timespec t0, t;
	char one[144], b[384];
	long long m0, m1;
	char *p;
	long j, c;
	int i, r;

	clock_gettime(CLOCK_MONOTONIC, &t0);
	m0 = (long long)t0.tv_sec * 1000 + t0.tv_nsec / 1000000;
	for (i = 0; i < n; i++) {
		/* v188: 睡前先留一行 W。停在 W 而等不到 H = usleep 没返回。 */
		snprintf(one, sizeof(one), "W%d wait %dms", i, ms);
		usleep((useconds_t)ms * 1000);
		clock_gettime(CLOCK_MONOTONIC, &t);
		m1 = (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000 - m0;
		r = bqread_all("/proc/bqtime", b, sizeof(b));
		if (r <= 0) {
			snprintf(one, sizeof(one), "H%d us fet r=%d", i, r);
		} else {
			p = strstr(b, "j=");
			j = p ? strtol(p + 2, NULL, 10) : -1;
			p = strstr(b, "c=");
			c = p ? strtol(p + 2, NULL, 10) : -1;
			snprintf(one, sizeof(one), "H%d ms=%lld j=%ld dt=%ld c=%ld",
				 i, m1, j, j - 4294892296L, c);
		}
	}
}

static int bqread(const char *path, char *o, int osz)
{
	static char buf[256];
	int fd, r, e;
	char *p;

	fd = open(path, O_RDONLY);
	if (fd < 0) {
		e = errno;
		return snprintf(o, osz, "open=%d\n", e);
	}
	r = read(fd, buf, sizeof(buf) - 1);
	e = errno;
	close(fd);
	if (r <= 0)
		return snprintf(o, osz, "read=%d/%d\n", r, e);
	buf[r] = 0;
	p = strchr(buf, 10);
	if (p)
		*p = 0;
	return snprintf(o, osz, "%s", buf);
}

/* v72：真正的 configfs ACM gadget；每步结果写进 g_gtrace 上屏 */
static int setup_usb_acm(void)
{
	char udc[128] = "";
	DIR *d;
	struct dirent *de;
	int i, r, fd;

	mkd("/sys/kernel/config");
	errno = 0;
	r = mount("configfs", "/sys/kernel/config", "configfs", 0, NULL);
	gt("cfgfs=%d/%d ", r, errno);

	d = opendir("/sys/class/udc");
	if (d) {
		while ((de = readdir(d))) {
			if (de->d_name[0] == '.')
				continue;
			snprintf(udc, sizeof(udc), "%s", de->d_name);
			break;
		}
		closedir(d);
	}
	if (!udc[0]) {
		gt("udc=none ");
		return -1;
	}
	snprintf(g_udc, sizeof(g_udc), "%s", udc);
	snprintf(bq_udc_state_path, sizeof(bq_udc_state_path),
		 "/sys/class/udc/%s/state", udc);
	snprintf(bq_udc_speed_path, sizeof(bq_udc_speed_path),
		 "/sys/class/udc/%s/current_speed", udc);
	snprintf(bq_udc_func_path, sizeof(bq_udc_func_path),
		 "/sys/class/udc/%s/function", udc);
	gt("udc=%s ", udc);

	r = mkd(GD);
	gt("g=%d ", r);
	if (r)
		return -1;

	wf(GD "/idVendor", "0x18d1");
	/* v293: PID 从 0xd001 提到 0xd002。Windows 按 (VID,PID,serial,接口号)
	 * 缓存设备节点，v291 那版 NCM 在 MI_02 上留下了一个 Error 节点，
	 * 换功能后光重插不一定能洗掉；换 PID = 全新实例路径，干净重装驱动。
	 * 同时 UDC 解绑这条路走不通：控制台正开着 ttyGS0，composite unbind
	 * 直接返回 EBUSY（16），所以别指望运行时重枚举。 */
	wf(GD "/idProduct", "0xd005");
	wf(GD "/bcdUSB", "0x0200");
	wf(GD "/bcdDevice", "0x0100");
	r = mkd(GD "/strings/0x409");
	wf(GD "/strings/0x409/serialnumber", "beyond1q");
	wf(GD "/strings/0x409/manufacturer", "beyond1q");
	wf(GD "/strings/0x409/product", "mainline acm");
	gt("s=%d ", r);

	r = mkd(GD "/configs/c.1");
	mkd(GD "/configs/c.1/strings/0x409");
	wf(GD "/configs/c.1/strings/0x409/configuration", "acm");
	wf(GD "/configs/c.1/MaxPower", "120");
	gt("c=%d ", r);

	r = mkd(GD "/functions/acm.usb0");
	gt("f=%d ", r);
	errno = 0;
	/* v76: symlink 的 target 由内核按 cwd 解析，必须给绝对路径 */
	r = symlink(GD "/functions/acm.usb0",
		     "/sys/kernel/config/usb_gadget/g1/configs/c.1/acm.usb0");
	gt("ln=%d/%d ", r, errno);

	/* v298: 回到 CDC NCM，但这次带对 WCID。
	 * 决定性证据：Windows 10 自带的 C:\Windows\INF\usbncm.inf 里，
	 * 唯一可用的匹配行是  USB\MS_COMP_WINNCM
	 * （USB\Class_02&SubClass_0d 那一行是注释掉的）。也就是说
	 * 只要在 os_desc 的 compatible_id 里写 "WINNCM"，Windows 就会
	 * 装自带的 UsbNcm 驱动，跟接口 class 长什么样无关。
	 * v291 的 NCM 之所以 Error，是因为那时根本没写 os_desc。
	 * os_desc 结构（内核 configfs.c 的 os_desc_link 只接受"配置"）：
	 *   ① 兼容 ID 挂在函数目录：functions/ncm.usb0/os_desc/interface.ncm/
	 *      （这个目录由 f_ncm 的 usb_os_desc_prepare_interf_dir 自动建）
	 *   ② 再把配置 symlink 到 os_desc/c.1 */
	errno = 0;
	r = mkd(GD "/functions/ncm.usb0");
	gt("ncm=%d/%d ", r, errno);
	if (r == 0 || errno == EEXIST) {
		errno = 0;
		r = symlink(GD "/functions/ncm.usb0",
			    "/sys/kernel/config/usb_gadget/g1/configs/c.1/ncm.usb0");
		gt("nln=%d/%d ", r, errno);

		wf(GD "/functions/ncm.usb0/os_desc/interface.ncm/compatible_id",
		   "WINNCM");
		wf(GD "/os_desc/use", "1");
		wf(GD "/os_desc/b_vendor_code", "0x01");
		wf(GD "/os_desc/qw_sign", "MSFT100");
		errno = 0;
		r = symlink(GD "/configs/c.1",
			    "/sys/kernel/config/usb_gadget/g1/os_desc/c.1");
		gt("odl=%d/%d ", r, errno);
	}

	/* 设备级三字节：0xEF/0x02/0x01 = Misc/Common/IAD，告诉 Windows
	 * "别按单个接口猜驱动，看 IAD"。安卓复合设备的标准写法。 */
	wf(GD "/bDeviceClass", "0xEF");
	wf(GD "/bDeviceSubClass", "0x02");
	wf(GD "/bDeviceProtocol", "0x01");

	fd = open("/sys/kernel/config/usb_gadget/g1/UDC", O_WRONLY);
	if (fd < 0) {
		gt("udcw=open%d/%d ", fd, errno);
		return -1;
	}
	/* v199: UDC 的写从设置流程里拆出去，放到 main 的最末尾。
	 * 这条写会触发 dwc3 的 pullup + 会话复位，历来就在这儿卡死；
	 * 先让所有观测数据落地，最后再冒这个险。
	 */
	close(fd);
	gt("UDC deferred ");
	return 0;
}

/* v199: 真正把 gadget 挂到 UDC 上。只在 main 的最末尾调用。 */
/* v239: pullup 返回后偷看一眼事件缓冲：GEVNTCOUNT(0) 与目标那页的头两个字。
 * 计数非 0 = 核心确实写进去了（DMA 通了）；头两个字是第一条事件的原始内容。
 */
static void bq_ev_peek(void)
{
	char s[96];
	int fd;
	void *rg;
	volatile u32 *cnt, *gint;

	fd = open("/dev/mem", O_RDWR | O_SYNC);
	if (fd < 0) {
		return;
	}
	rg = mmap(NULL, 0x10000, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
		  (off_t)0xa600000UL);
	if (rg == MAP_FAILED) {
		return;
	}
	cnt = (volatile u32 *)((char *)rg + 0xc40c);	/* GEVNTCOUNT(0) */
	gint = (volatile u32 *)((char *)rg + 0xc010);	/* GINTSTS */
	snprintf(s, sizeof(s), "bqA cnt=%08x gint=%08x", *cnt, *gint);
}

/* v246: 开机这次上拉主机看不见，非得人手拔插一次 —— 因为 bootloader 交过来
 * 时 DCTL.RUN 已经是 1（不动的寄存器读数证实），我们再写 RUN=1 没有 0->1
 * 的上升沿，D+ 上拉就没有真正"重新拉"过一次，而主机只认插拔沿。
 * 解法不靠人：主动把上拉打下去 200ms 再拉起来，等价于一次拔插。
 */
#define BQ_UDC_STATE bq_udc_state_path

static int udc_is_configured(void)
{
	char st[48] = "";

	rd_file(BQ_UDC_STATE, st, sizeof(st));
	return !strcmp(st, "configured");
}

static void klog(const char *fmt, ...);
static void plog(const char *fmt, ...);
static unsigned int bq_dsts(void);

static void udc_soft_connect(int on)
{
	int fd, r;

	char path[128];

	snprintf(path, sizeof(path), "/sys/class/udc/%s/soft_connect",
		 g_udc[0] ? g_udc : "a600000.dwc3");
	fd = open(path, O_WRONLY);
	if (fd < 0)
		return;
	r = write(fd, on ? "connect" : "disconnect", on ? 7 : 10);
	(void)r;
	close(fd);
}

/* 造一次"拔插沿"。快路用 soft_connect（不动 function，tty 不会消失）；
 * 没效果再走兜底：把 UDC 解绑再绑回去（会重建 tty，所以必须在打开
 * /dev/ttyGS0 之前做，本函数只从 usb_connect 里调用）。
 */
static void udc_replug(void)
{
	char udc[128];
	int fd, r;

	udc_soft_connect(0);
	usleep(200000);
	udc_soft_connect(1);
	usleep(250000);
	if (udc_is_configured())
		return;

	snprintf(udc, sizeof(udc), "%s", g_udc);
	fd = open("/sys/kernel/config/usb_gadget/g1/UDC", O_WRONLY);
	if (fd < 0)
		return;
	r = write(fd, "\n", 1);	/* 只剩换行 = 解绑 */
	(void)r;
	close(fd);
	usleep(400000);
	fd = open("/sys/kernel/config/usb_gadget/g1/UDC", O_WRONLY);
	if (fd < 0)
		return;
	r = write(fd, udc, strlen(udc));
	(void)r;
	close(fd);
	usleep(250000);
}

/* v248: 每一轮只做一次"造沿"（soft_connect 0→1），把变量减到一个 ——
 * 内核那边按第几次 pullup 换一套造沿手段（见 gadget.c 的 b1q_rung_prep），
 * 这里只负责一轮一轮地给，并把结果打在屏上。不再混用"UDC 解绑重绑"，
 * 因为那是两个变量叠在一起，出了结果也说不清是谁起的作用。
 */
/* v308: 这里原来是"6 轮 soft_connect 0->1 造沿"。
 * fix3e 的 dmesg 记录里 76.72s 那条
 *   soft_connect_store -> usb_gadget_disconnect_locked ->
 *   dwc3_gadget_pullup -> dwc3_gadget_soft_disconnect
 * 就是它第 N 次往 soft_connect 写 0 时炸的：每轮还要在 -110 上等满 5 秒，
 * 六轮正好七十多秒。它一次都没让主机看见设备，却把整台机器带走。
 * 现在只在 bind 之后轮询 udc 状态，谁也别再去推那条边。 */
static void udc_ensure_connected(void)
{
	char st[48] = "";
	int i;

	for (i = 0; i < 15; i++) {
		if (udc_is_configured())
			break;
		usleep(300000);
	}
	rd_file(BQ_UDC_STATE, st, sizeof(st));
	klog("BQ_INIT udc_wait tries=%d state=%s\n", i, st);
}

static int usb_connect(void)
{
	char udc[128];
	int fd, r;

	snprintf(udc, sizeof(udc), "%s", g_udc);
	if (!udc[0])
		return -1;
	fd = open("/sys/kernel/config/usb_gadget/g1/UDC", O_WRONLY);
	if (fd < 0) {
		return -1;
	}
	errno = 0;
	r = write(fd, udc, strlen(udc));
	bq_bind_r = r;
	bq_bind_errno = errno;
	plog("udc_bind r=%d errno=%d udc=%s\n", r, errno, udc);
	klog("BQ_INIT udc_bind r=%d errno=%d udc=%s\n", r, errno, udc);
	close(fd);
	/* v246：写进 UDC 不等于"主机看得见"，这里把拔插做进代码 */
	udc_ensure_connected();
	{
		char st[48] = "", fn[64] = "", sp[24] = "";
		unsigned long d0 = bq_dsts();
		int tty;

		rd_file(BQ_UDC_STATE, st, sizeof(st));
		rd_file(bq_udc_func_path, fn, sizeof(fn));
		rd_file(bq_udc_speed_path, sp, sizeof(sp));
		tty = (access("/dev/ttyGS0", F_OK) == 0);
		plog("udc_state=%s dsts=%08x\n", st, d0);
		/* fix3r: bind_r/errno 与 function 决定"到底绑上没有"，
		 * state 只反映 gadget->state（usb_state_string），不能用来判绑定。 */
		klog("BQ_INIT VERDICT bind_r=%d bind_errno=%d state=%s speed=%s func=%s dsts=%08x tty=%d\n",
		     bq_bind_r, bq_bind_errno, st, sp, fn, d0, tty);
	}
	bq_ev_peek();
	return 0;
}

/* ---------------- v243: ttyGS0 串口控制台 ---------------- */
/* 把 v241/v242 打通的那条 CDC ACM 链路从"能收发"变成"能查东西"。
 * 三条硬约束：
 *  1) PID1 不能被阻塞 —— 控制台跑在 fork 出来的子进程里，PID1 照旧 250ms 喂狗；
 *  2) 不许挂在内核里 —— 只用 /dev/mem、/proc、/sys，任何一步失败就回一行错误；
 *  3) 只读 —— 不给"写物理内存"的入口，避免一条命令把板子写死。
 */
static int con_fd = -1;
static const char *g_con_dev = "/dev/ttyGS0";	/* v274: 控制台可以挂在 ttyGS0 或 tty1 */
static int g_fbcon;				/* v274: /proc/fb 非空 = fbcon 接管了屏幕 */
static char con_line[120];
static int con_len;
static int con_greet = 1;	/* 下次收到字时先打招呼（开端口时主机清缓冲，早发必丢） */
static int g_i2c_mux_ok = -1;
static int g_muic_ok = -1;		/* v269: 0=没切 1=本来就在 USB 2=已强制切到 USB */
static unsigned char g_muic_before = 0xff, g_muic_after = 0xff;
static void bq_mux_usb_i2c(void);
static unsigned int bq_dsts(void);
static void cmd_muicsw(char *a);
static void cmd_bat(char *a);
static void cmd_blank(char *a);
static void cmd_fill(char *a);
static void cmd_vt(char *a);
static void cmd_gov(char *a);
static void cmd_boot(const char *a);
static void klog(const char *fmt, ...);

/* v291: 不依赖 ip/ifconfig 给网卡配地址（initramfs 里没有这些工具）。
 * 直接用 AF_INET 的 socket + ioctl，标准做法。 */
static int if_set_addr(const char *name, const char *ip, const char *mask)
{
	int s, r = -1;
	struct ifreq ifr;
	struct sockaddr_in *sin;

	s = socket(AF_INET, SOCK_DGRAM, 0);
	if (s < 0)
		return -1;

	memset(&ifr, 0, sizeof(ifr));
	strncpy(ifr.ifr_name, name, IFNAMSIZ - 1);

	sin = (struct sockaddr_in *)&ifr.ifr_addr;
	sin->sin_family = AF_INET;
	if (inet_pton(AF_INET, ip, &sin->sin_addr) != 1)
		goto out;
	if (ioctl(s, SIOCSIFADDR, &ifr) < 0)
		goto out;

	sin = (struct sockaddr_in *)&ifr.ifr_netmask;
	sin->sin_family = AF_INET;
	if (inet_pton(AF_INET, mask, &sin->sin_addr) != 1)
		goto out;
	if (ioctl(s, SIOCSIFNETMASK, &ifr) < 0)
		goto out;

	if (ioctl(s, SIOCGIFFLAGS, &ifr) < 0)
		goto out;
	ifr.ifr_flags |= IFF_UP | IFF_RUNNING;
	if (ioctl(s, SIOCSIFFLAGS, &ifr) < 0)
		goto out;
	r = 0;
out:
	close(s);
	return r;
}

/* usb0 出现（主机枚举并绑定 NCM）之后才谈得上配地址。
 * PID1 每 2 秒来看一眼，配好一次就记住。 */
static void bq_net_up(void)
{
	static int done;

	if (done)
		return;
	if (access("/sys/class/net/usb0", F_OK))
		return;
	/* 链路本地地址：Windows 该网卡没 DHCP 时自动落在 169.254.0.0/16，
	 * 与手机同段，不需要管理员在主机侧配 IP 就能通。 */
	if (if_set_addr("usb0", "169.254.55.1", "255.255.0.0")) {
		klog("net: usb0 addr failed\n");
		return;
	}
	done = 1;
	klog("net: usb0 up 169.254.55.1/16\n");
}
static void cmd_dmesg(char *a);
static void bq_fbcon_probe(void);
#define BQ_MUIC_BUS	4
/* v269: 0x66 是 PMIC/haptic，真正管 D+/D- 的 MUIC(USBC) 在 0x25 */
#define BQ_MUIC_MAX	0x25

static int g_net_fd = -1;
static int g_con_mute;		/* fix3z12: 处理 netd 命令时不碰 tty */
static int g_netd_pid = -1;

/* Legacy bqcon screen mirror retired with the standard DRM_CLIENT_LOG boot
 * console.  Writing screen output back into /dev/kmsg just duplicated every
 * line as a high-priority printk record on drm_log (and disabled printk
 * timestamps).  Keep the helpers as no-ops so the initramfs console path
 * stays linked, but the screen now receives kernel printk only.
 */
static void screen_kmsg(const char *buf, int n)
{
	(void)buf;
	(void)n;
}

static void screen_puts(const char *s)
{
	screen_kmsg(s, (int)strlen(s));
}

static void screen_printf(const char *fmt, ...)
{
	char b[480];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(b, sizeof(b), fmt, ap);
	va_end(ap);
	if (n <= 0)
		return;
	if (n > (int)sizeof(b) - 1)
		n = (int)sizeof(b) - 1;
	screen_kmsg(b, n);
}

static void con_write(const char *buf, int n)
{
	int off = 0, spin = 0;

	if (n > 0)
		screen_kmsg(buf, n);	/* fix3z26: 控制台输出上屏 */
	if (g_net_fd >= 0 && n > 0)
		write(g_net_fd, buf, n);
	if (g_con_mute)
		return;

	while (off < n && con_fd >= 0) {
		int r = write(con_fd, buf + off, n - off);

		if (r > 0) {
			off += r;
			spin = 0;
			continue;
		}
		if (errno != EAGAIN && errno != EINTR)
			break;
		if (++spin > 200)	/* 主机不读就丢，绝不在这里睡死 */
			break;
		usleep(2000);
	}
}

static void con_puts(const char *s)
{
	con_write(s, strlen(s));
}

static void con_printf(const char *fmt, ...)
{
	char b[480];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(b, sizeof(b), fmt, ap);
	va_end(ap);
	if (n <= 0)
		return;
	if (n > (int)sizeof(b) - 1)
		n = (int)sizeof(b) - 1;
	con_write(b, n);
}

/* 映射物理区间，只读。返回 NULL 表示失败。 */
static void *con_map(unsigned long addr, unsigned long len)
{
	unsigned long base = addr & ~0xfffUL;
	unsigned long off = addr - base;
	unsigned long sz = (off + len + 0xfffUL) & ~0xfffUL;
	int fd;
	void *p;

	fd = open("/dev/mem", O_RDONLY | O_SYNC);
	if (fd < 0)
		return NULL;
	p = mmap(NULL, sz, PROT_READ, MAP_SHARED, fd, (off_t)base);
	close(fd);
	if (p == MAP_FAILED)
		return NULL;
	return (char *)p + off;
}

/* v263: 可写映射，只给 rw/ww 用来直接摸 TLMM（pinctrl 驱动会静默复位，
 * 只能绕过它自己改引脚功能）。 */
static void *con_map_rw(unsigned long addr, unsigned long len)
{
	unsigned long base = addr & ~0xfffUL;
	unsigned long off = addr - base;
	unsigned long sz = (off + len + 0xfffUL) & ~0xfffUL;
	int fd;
	void *p;

	fd = open("/dev/mem", O_RDWR | O_SYNC);
	if (fd < 0)
		return NULL;
	p = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)base);
	close(fd);
	if (p == MAP_FAILED)
		return NULL;
	return (char *)p + off;
}

static void con_hexdump(unsigned long addr, const void *p, int len){
	const unsigned char *b = p;
	int i, j;

	for (i = 0; i < len; i += 16) {
		con_printf("%08lx:", addr + i);
		for (j = 0; j < 16 && i + j < len; j++)
			con_printf(" %02x", b[i + j]);
		con_puts("\r\n");
	}
}

static void cmd_st(void)
{
	char st[48] = "?", sp[24] = "?";

	rd_file(BQ_UDC_STATE, st, sizeof(st));
	rd_file(bq_udc_speed_path, sp, sizeof(sp));
	con_printf("state=%s speed=%s dwc3irq=%lu\r\n", st, sp, irq_count_dwc3());
}

static void cmd_ev(void)
{
	volatile u32 *cnt, *gint;
	void *p = con_map(0xa600000UL, 0x10000);

	if (!p) {
		con_puts("mem map fail\r\n");
		return;
	}
	cnt = (volatile u32 *)((char *)p + 0xc40c);
	gint = (volatile u32 *)((char *)p + 0xc010);
	con_printf("GEVNTCOUNT=%08x GINTSTS=%08x\r\n", *cnt, *gint);
}

static void cmd_reg(const char *a)
{
	unsigned long off;
	void *p;

	if (!a || !*a) {
		con_puts("usage: reg <hex off>\r\n");
		return;
	}
	off = strtoul(a, NULL, 16);
	if (off > 0xfffc) {
		con_puts("off range 0..fffc\r\n");
		return;
	}
	p = con_map(0xa600000UL + off, 4);
	if (!p) {
		con_puts("mem map fail\r\n");
		return;
	}
	con_printf("%06lx = %08x\r\n", off, *(volatile u32 *)p);
}

static void cmd_mem(const char *a)
{
	unsigned long addr, len = 64;
	char *end;
	void *p;

	while (a && *a == ' ')
		a++;
	if (!a || !*a) {
		con_puts("usage: mem <hex addr> [hex len]\r\n");
		return;
	}
	addr = strtoul(a, &end, 16);
	while (*end == ' ')
		end++;
	if (*end)
		len = strtoul(end, NULL, 16);
	if (len > 512)
		len = 512;
	if (addr < 0x40000000UL) {	/* 低地址不给看，避免踩到外围 */
		con_puts("addr too low\r\n");
		return;
	}
	p = con_map(addr, len);
	if (!p) {
		con_puts("mem map fail\r\n");
		return;
	}
	con_hexdump(addr, p, (int)len);
}

/* ---------------- v263: 直接读写物理地址（TLMM 专用） ----------------
 * TLMM 在 0x3100000/0x3500000/0x3900000/0x3d00000，全在 0x40000000 以下，
 * cmd_mem 的"低地址不给看"挡住了。这里单开两个命令：
 *   rw <hex addr> [hex len]   只读，允许 >= 0x100000
 *   ww <hex addr> <hex val>   写 32 位，只允许 0x3000000..0x3ffffff（TLMM 四块）
 */
static void cmd_rw(const char *a)
{
	unsigned long addr, len = 32;
	char *end;
	void *p;

	while (a && *a == ' ')
		a++;
	if (!a || !*a) {
		con_puts("usage: rw <hex addr> [hex len]\r\n");
		return;
	}
	addr = strtoul(a, &end, 16);
	while (*end == ' ')
		end++;
	if (*end)
		len = strtoul(end, NULL, 16);
	if (len > 512)
		len = 512;
	if (addr < 0x100000UL) {
		con_puts("addr too low\r\n");
		return;
	}
	/* v266: 必须用可写映射来读。实测过：PROT_READ 的 /dev/mem 映射读
	 * 设备寄存器会稳定返回 0（同一个地址用可写映射读就是真实值），
	 * 这个坑直接把我骗了一轮。 */
	p = con_map_rw(addr, len);
	if (!p) {
		con_puts("rw map fail\r\n");
		return;
	}
	con_hexdump(addr, p, (int)len);
}

static void cmd_ww(const char *a)
{
	unsigned long addr, val;
	char *end;
	volatile unsigned int *p;
	unsigned int old;

	while (a && *a == ' ')
		a++;
	if (!a || !*a) {
		con_puts("usage: ww <hex addr> <hex val>\r\n");
		return;
	}
	addr = strtoul(a, &end, 16);
	while (*end == ' ')
		end++;
	if (!*end) {
		con_puts("usage: ww <hex addr> <hex val>\r\n");
		return;
	}
	val = strtoul(end, NULL, 16);
	if (addr < 0x3000000UL || addr > 0x3ffffffUL) {
		con_puts("ww only 0x3000000..0x3ffffff\r\n");
		return;
	}
	p = con_map_rw(addr, 4);
	if (!p) {
		con_puts("ww map fail\r\n");
		return;
	}
	old = *p;
	*p = (unsigned int)val;
	con_printf("ww %lx: %08x -> %08x rb=%08x\r\n", addr, old,
		   (unsigned int)val, *p);
}

static void cmd_cat(const char *a){
	char buf[400];
	int n;

	while (a && *a == ' ')
		a++;
	if (!a || !*a) {
		con_puts("usage: cat <path>\r\n");
		return;
	}
	n = rd_file(a, buf, sizeof(buf) - 1);
	if (n < 0) {
		con_printf("cat: %s fail\r\n", a);
		return;
	}
	buf[n] = 0;
	con_puts(buf);
	if (n && buf[n - 1] != '\n')
		con_puts("\r\n");
}

/* ---- 块设备最小工具：给"往 misc 写 BCB"这一步用 ----
 * blkr <dev> <off> <len>      按字节十六进制看
 * blkw <dev> <off> <hex...>   按字节写（"00ff12" 或 "00 ff 12" 都认）
 * bcb  <dev> [cmd]            在偏移 0 写一条 Android bootloader_message
 *                             （command 默认 bootonce-bootloader）
 * 全部用绝对偏移，不认分区表。写之前都把旧内容读一遍打出来，防手滑。
 */
static int bq_hexv(int c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

/* ===================================================================
 * fix3z: UFS 通了之后还差的三件事，全部在用户态补
 *   1) devtmpfs 在这台机器上没给块设备建节点（/dev 里只有 mem/null/tty），
 *      所以按 /sys/block/sda/sdaN/dev 的 major:minor 自己 mknod。
 *   2) 分区身份一律以 /sys/block/sda/sdaN/uevent 里的 PARTNAME 为准，
 *      不写死 sdaNN（boot 在现场是 sda21，但那是结果不是契约）。
 *   3) /data 的挂载必须等 UFS 真正扫完（0.6s 那个早期时刻必然 ENOENT），
 *      f2fs 优先、ext4 兜底。
 * =================================================================== */

static int g_ufs_done;		/* 一次成功的补节点+/data 挂载之后置 1 */
static int g_ufs_try;		/* /data 挂载失败计数，够了就不再刷屏 */

/* 读第 i 个分区的 PARTNAME；成功返回 0 并写 out */
static int bq_part_name(int i, char *out, int sz)
{
	char p[96], b[512];
	char *k, *e;
	int j = 0;

	snprintf(p, sizeof(p), "/sys/block/sda/sda%d/uevent", i);
	if (rd_file(p, b, sizeof(b)) <= 0)
		return -1;
	k = strstr(b, "PARTNAME=");
	if (!k)
		return -1;
	k += 9;
	e = k;
	while (*e && *e != '\n' && *e != '\r')
		e++;
	while (k < e && j < sz - 1)
		out[j++] = *k++;
	out[j] = 0;
	return 0;
}

/* 按名字找分区号；kb 非 NULL 时回填分区大小（KiB） */
static int bq_part_by_name(const char *name, unsigned long *kb)
{
	char nm[64], p[96], b[64];
	int i;

	for (i = 0; i < 64; i++) {
		if (bq_part_name(i, nm, sizeof(nm)))
			continue;
		if (strcmp(nm, name))
			continue;
		if (kb) {
			unsigned long long sec = 0;

			*kb = 0;
			snprintf(p, sizeof(p), "/sys/block/sda/sda%d/size", i);
			if (rd_file(p, b, sizeof(b)) > 0) {
				sec = strtoull(b, NULL, 10);
				*kb = (unsigned long)(sec / 2);
			}
		}
		return i;
	}
	return -1;
}

/* 按 sysfs 的 major:minor 建 /dev/sdaN */
static int bq_mknod_part(int i)
{
	char p[96], b[64], node[32];
	unsigned maj = 0, min = 0;

	snprintf(node, sizeof(node), "/dev/sda%d", i);
	if (access(node, F_OK) == 0)
		return 0;
	snprintf(p, sizeof(p), "/sys/block/sda/sda%d/dev", i);
	if (rd_file(p, b, sizeof(b)) <= 0)
		return -1;
	if (sscanf(b, "%u:%u", &maj, &min) != 2)
		return -1;
	if (mknod(node, S_IFBLK | 0600, makedev(maj, min)) && errno != EEXIST)
		return -1;
	return 0;
}

/* 整盘节点 /dev/sda（读分区表、hexdump 用） */
static int bq_mknod_disk(void)
{
	char b[64];
	unsigned maj = 0, min = 0;

	if (access("/dev/sda", F_OK) == 0)
		return 0;
	if (rd_file("/sys/block/sda/dev", b, sizeof(b)) <= 0)
		return -1;
	if (sscanf(b, "%u:%u", &maj, &min) != 2)
		return -1;
	if (mknod("/dev/sda", S_IFBLK | 0600, makedev(maj, min)) &&
	    errno != EEXIST)
		return -1;
	return 0;
}

/* UFS 是否已经扫完；扫完就补齐所有分区节点。返回 0 = 就绪 */
static int bq_ufs_ready(int *nparts)
{
	int i, n = 0;

	if (access("/sys/block/sda", F_OK))
		return -1;
	bq_mknod_disk();
	for (i = 0; i < 64; i++)
		if (bq_mknod_part(i) == 0)
			n++;
	if (nparts)
		*nparts = n;
	return 0;
}

/* /data 的设备节点：以 PARTNAME=userdata 为准，找不到了才退回 sda31 */
static const char *bq_data_dev(void)
{
	static char dev[32];
	int n = bq_part_by_name("userdata", NULL);

	if (n < 0)
		n = 31;
	bq_mknod_part(n);
	snprintf(dev, sizeof(dev), "/dev/sda%d", n);
	return dev;
}

static int bq_data_mount(void)
{
	const char *dev = bq_data_dev();
	int e1 = 0, e2 = 0;

	mkdir("/data", 0755);
	if (mount(dev, "/data", "f2fs", 0, NULL) == 0)
		return 0;
	if (errno == EBUSY)
		return 0;
	e1 = errno;
	if (mount(dev, "/data", "ext4", 0, NULL) == 0)
		return 0;
	if (errno == EBUSY)
		return 0;
	e2 = errno;
	klog("BQ_INIT data mount %s f2fs=%d ext4=%d\n", dev, e1, e2);
	return -1;
}

static int bq_split_dev(const char *a, char *path, int pathsz, const char **rest)
{
	const char *p = a, *q;
	int i;

	while (p && *p == ' ')
		p++;
	if (!p || !*p)
		return -1;
	q = strchr(p, ' ');
	if (!q)
		return -1;
	i = (int)(q - p);
	if (i > pathsz - 1)
		i = pathsz - 1;
	memcpy(path, p, i);
	path[i] = 0;
	while (*q == ' ')
		q++;
	*rest = q;
	return 0;
}

static void cmd_blkr(const char *a)
{
	char path[64];
	unsigned char buf[256];
	const char *rest;
	char *end;
	unsigned long off, len;
	ssize_t n;
	int fd;

	if (bq_split_dev(a, path, sizeof(path), &rest)) {
		con_puts("usage: blkr <dev> <off> <len>\r\n");
		return;
	}
	off = strtoul(rest, &end, 0);
	len = strtoul(end, NULL, 0);
	if (!len)
		len = 64;
	if (len > sizeof(buf))
		len = sizeof(buf);
	fd = open(path, O_RDONLY);
	if (fd < 0) {
		con_printf("blkr: open %s errno=%d\r\n", path, errno);
		return;
	}
	n = pread(fd, buf, len, (off_t)off);
	close(fd);
	if (n <= 0) {
		con_printf("blkr: read errno=%d\r\n", errno);
		return;
	}
	con_hexdump(off, buf, (int)n);
}

static void cmd_blkw(const char *a)
{
	char path[64];
	unsigned char buf[256], rb[256];
	const char *rest, *r;
	int cnt = 0, hi = -1, fd;
	ssize_t n;

	if (bq_split_dev(a, path, sizeof(path), &rest)) {
		con_puts("usage: blkw <dev> <off> <hex...>\r\n");
		return;
	}
	{
		char *end;
		unsigned long off = strtoul(rest, &end, 0);

		for (r = end; *r && cnt < (int)sizeof(buf); r++) {
			int v = bq_hexv(*r);

			if (v < 0)
				continue;
			if (hi < 0) {
				hi = v;
			} else {
				buf[cnt++] = (unsigned char)(hi * 16 + v);
				hi = -1;
			}
		}
		if (!cnt) {
			con_puts("blkw: no data\r\n");
			return;
		}
		fd = open(path, O_RDWR);
		if (fd < 0) {
			con_printf("blkw: open %s errno=%d\r\n", path, errno);
			return;
		}
		n = pwrite(fd, buf, cnt, (off_t)off);
		fsync(fd);
		con_printf("blkw: %d bytes -> %s@%lu ret=%d\r\n", cnt, path, off,
			   (int)n);
		if (n == cnt) {
			ssize_t m = pread(fd, rb, cnt, (off_t)off);

			if (m > 0)
				con_hexdump(off, rb, (int)m);
		}
		close(fd);
	}
}

/* Android bootloader_message：command[32] status[32] recovery[768] stage[32] */
#define BCB_LEN 1088

/* ===================================================================
 * fix3z: flashboot —— 在 Linux 里直接把 boot.img 写进 boot 分区
 *
 * 目标：把"回安卓 → adb dd → 重启回 Linux"这一趟彻底去掉。
 * 安全边界（每条都是硬拒，不做"尽力而为"）：
 *   - 目标分区按 PARTNAME=boot 找，不写死分区号；
 *   - 源文件大小必须与分区大小严格相等（64 MiB），不等直接拒；
 *   - 写完 fsync，再全量回读做 FNV-1a 64 比对 + 首/中/尾 各 4 KiB 采样比对；
 *   - 只有两样都过，"flashboot reboot" 才会真的重启，避免刷坏后自动重启。
 * =================================================================== */
#define FB_CHUNK	(64 * 1024)
#define FB_SAMPLE	4096

static void fb_usage(void)
{
	con_puts("usage: flashboot <path>         write + verify only\r\n"
		 "       flashboot reboot <path>  write + verify, then reboot -f\r\n"
		 "  target partition = the one with PARTNAME=boot\r\n"
		 "  refuses unless file size == partition size, verifies by\r\n"
		 "  full read-back (FNV-1a 64) + 3x4KiB samples\r\n");
}

static unsigned long long fb_fnv(const unsigned char *s, int n,
				 unsigned long long h)
{
	while (n-- > 0) {
		h ^= (unsigned long long)(*s++);
		h *= 1099511628211ULL;
	}
	return h;
}

/* 把 sysfs/proc 里的文本按 CRLF 打到控制台（cat_file 走的是 kmsg/out） */
static void bq_con_cat(const char *path, int max)
{
	char in[256], out[560];
	int fd, n, tot = 0;

	fd = open(path, O_RDONLY);
	if (fd < 0) {
		con_printf("open %s errno=%d\r\n", path, errno);
		return;
	}
	while ((n = read(fd, in, sizeof(in))) > 0 && tot < max) {
		int i, o = 0;

		for (i = 0; i < n && o < (int)sizeof(out) - 2; i++) {
			if (in[i] == '\n') {
				out[o++] = '\r';
				out[o++] = '\n';
			} else if (in[i] != '\r') {
				out[o++] = in[i];
			}
		}
		if (o)
			con_write(out, o);
		tot += n;
	}
	close(fd);
}

static void cmd_ufsstat(char *a)
{
	int i, n = 0, mounted = 0;
	char p[128];

	(void)a;
	con_puts("-- /proc/scsi/scsi --\r\n");
	bq_con_cat("/proc/scsi/scsi", 4096);
	con_puts("-- sda partitions (PARTNAME) --\r\n");
	for (i = 0; i < 64; i++) {
		char nm[64], dev[64], sz[96];
		unsigned long kb = 0;
		char b[64];
		unsigned maj = 0, min = 0;

		if (bq_part_name(i, nm, sizeof(nm)))
			continue;
		n++;
		snprintf(p, sizeof(p), "/sys/block/sda/sda%d/size", i);
		if (rd_file(p, sz, sizeof(sz)) > 0)
			kb = (unsigned long)(strtoull(sz, NULL, 10) / 2);
		dev[0] = 0;
		snprintf(p, sizeof(p), "/sys/block/sda/sda%d/dev", i);
		if (rd_file(p, b, sizeof(b)) > 0 &&
		    sscanf(b, "%u:%u", &maj, &min) == 2)
			snprintf(dev, sizeof(dev), "%u:%u", maj, min);
		con_printf("  sda%-3d %-12s %8lu KiB  dev=%s\r\n", i, nm, kb,
			   dev);
	}
	con_printf("parts=%d\r\n", n);
	con_puts("-- /data --\r\n");
	{
		char t[4096];
		int fd = open("/proc/mounts", O_RDONLY);

		if (fd >= 0) {
			int r = read(fd, t, sizeof(t) - 1);

			close(fd);
			if (r > 0) {
				char *k, *e;

				t[r] = 0;
				k = strstr(t, " /data ");
				if (k) {
					mounted = 1;
					e = k;
					while (e > t && *e != '\n')
						e--;
					if (*e == '\n')
						e++;
					{
						int len = 0;

						while (e[len] && e[len] != '\n')
							len++;
						if (len > 160)
							len = 160;
						con_printf("  %.*s\r\n", len, e);
					}
				}
			}
		}
	}
	if (!mounted)
		con_puts("  not mounted (run 'mnt' or wait for ufs tick)\r\n");
	con_printf("ufs: data_dev=%s\r\n", bq_data_dev());
}

static void cmd_flashboot(char *a)
{
	char src[128], dev[32];
	unsigned char *buf = NULL;
	static unsigned char sa[FB_SAMPLE], sb[FB_SAMPLE];
	unsigned long long hsrc = 14695981039346656037ULL;
	unsigned long long hrb = 14695981039346656037ULL;
	unsigned long long tot = 0, psize;
	unsigned long kb = 0;
	struct stat st;
	int pn, fd = -1, pfd = -1, r, j = 0;
	int reboot_after = 0, magic_ok = 0, cmp_ok = 1, ok = 0;

	while (a && *a == ' ')
		a++;
	if (!a || !*a) {
		fb_usage();
		return;
	}
	if (!strncmp(a, "reboot", 6) && (!a[6] || a[6] == ' ')) {
		reboot_after = 1;
		a += 6;
		while (*a == ' ')
			a++;
		if (!*a) {
			fb_usage();
			return;
		}
	}
	while (a[j] && a[j] != ' ' && j < (int)sizeof(src) - 1) {
		src[j] = a[j];
		j++;
	}
	src[j] = 0;

	pn = bq_part_by_name("boot", &kb);
	if (pn < 0) {
		con_puts("flashboot: no partition with PARTNAME=boot\r\n");
		klog("BQ_INIT flashboot nosrcpart\n");
		return;
	}
	bq_mknod_part(pn);
	snprintf(dev, sizeof(dev), "/dev/sda%d", pn);
	psize = (unsigned long long)kb * 1024ULL;

	fd = open(src, O_RDONLY);
	if (fd < 0) {
		con_printf("flashboot: open %s errno=%d\r\n", src, errno);
		return;
	}
	if (fstat(fd, &st) != 0) {
		con_printf("flashboot: stat %s errno=%d\r\n", src, errno);
		close(fd);
		return;
	}
	if ((unsigned long long)st.st_size != psize) {
		con_printf("flashboot: size mismatch src=%llu %s=%llu, refused\r\n",
			   (unsigned long long)st.st_size, dev, psize);
		klog("BQ_INIT flashboot sizemismatch src=%llu part=%llu\n",
		     (unsigned long long)st.st_size, psize);
		close(fd);
		return;
	}
	r = (int)pread(fd, sa, 8, 0);
	magic_ok = (r == 8 && memcmp(sa, "ANDROID!", 8) == 0);
	if (!magic_ok)
		con_puts("flashboot: warning: no ANDROID! magic at offset 0\r\n");

	buf = malloc(FB_CHUNK);
	if (!buf) {
		con_puts("flashboot: out of memory\r\n");
		close(fd);
		return;
	}
	pfd = open(dev, O_RDWR);
	if (pfd < 0) {
		con_printf("flashboot: open %s errno=%d\r\n", dev, errno);
		goto done;
	}

	while ((r = read(fd, buf, FB_CHUNK)) > 0) {
		int off = 0;

		hsrc = fb_fnv(buf, r, hsrc);
		while (off < r) {
			int w = (int)write(pfd, buf + off, r - off);

			if (w <= 0) {
				con_printf("flashboot: write errno=%d at %llu\r\n",
					   errno, tot + (unsigned long long)off);
				goto done;
			}
			off += w;
		}
		tot += (unsigned long long)r;
	}
	if (r < 0) {
		con_printf("flashboot: read src errno=%d\r\n", errno);
		goto done;
	}
	if (tot != psize) {
		con_printf("flashboot: short read src %llu/%llu\r\n", tot, psize);
		goto done;
	}
	if (fsync(pfd) != 0) {
		con_printf("flashboot: fsync errno=%d\r\n", errno);
		goto done;
	}

	/* 全量回读：这一段才是"真的写进去了"的唯一证据 */
	if (lseek(pfd, 0, SEEK_SET) != 0) {
		con_printf("flashboot: lseek errno=%d\r\n", errno);
		goto done;
	}
	{
		unsigned long long got = 0;

		while (got < tot) {
			unsigned long long left = tot - got;
			int want = left > FB_CHUNK ? FB_CHUNK : (int)left;
			int n2 = (int)read(pfd, buf, want);

			if (n2 <= 0) {
				con_printf("flashboot: readback errno=%d at %llu\r\n",
					   errno, got);
				goto done;
			}
			hrb = fb_fnv(buf, n2, hrb);
			got += (unsigned long long)n2;
		}
	}

	/* 三点采样：首 / 中 / 尾 各 4 KiB，直接和源文件比 */
	{
		off_t spots[3];
		int i;

		spots[0] = 0;
		spots[1] = (off_t)((tot / 2) & ~((unsigned long long)FB_SAMPLE - 1));
		spots[2] = (off_t)(tot - FB_SAMPLE);
		for (i = 0; i < 3; i++) {
			int a1 = (int)pread(fd, sa, FB_SAMPLE, spots[i]);
			int b1 = (int)pread(pfd, sb, FB_SAMPLE, spots[i]);

			if (a1 != FB_SAMPLE || b1 != FB_SAMPLE ||
			    memcmp(sa, sb, FB_SAMPLE)) {
				cmp_ok = 0;
				con_printf("flashboot: sample[%d] @%lld mismatch\r\n",
					   i, (long long)spots[i]);
			}
		}
	}

	ok = (hsrc == hrb) && cmp_ok;
	con_printf("BQ flashboot: write ok addr=%s bytes=%llu magic=%d sha_ok=%d cmp_ok=%d\r\n",
		   dev, tot, magic_ok, hsrc == hrb, cmp_ok);
	klog("BQ_INIT flashboot addr=%s bytes=%llu magic=%d sha_ok=%d cmp_ok=%d\n",
	     dev, tot, magic_ok, hsrc == hrb, cmp_ok);
	plog("flashboot %s bytes=%llu sha_ok=%d cmp_ok=%d\n", dev, tot,
	     hsrc == hrb, cmp_ok);

	if (reboot_after) {
		if (ok) {
			con_puts("flashboot: verified, rebooting into new image\r\n");
			sync();
			sleep(1);
			reboot(RB_AUTOBOOT);
		} else {
			con_puts("flashboot: verify FAILED, staying put\r\n");
		}
	}

done:
	if (pfd >= 0)
		close(pfd);
	close(fd);
	free(buf);
}

static void cmd_bcb(const char *a)
{
	char path[64], msg[BCB_LEN], old[33], rb[33];
	const char *rest;
	int fd;
	ssize_t n;

	if (bq_split_dev(a, path, sizeof(path), &rest)) {
		con_puts("usage: bcb <dev> [command]\r\n");
		return;
	}
	memset(msg, 0, sizeof(msg));
	snprintf(msg, 32, "%s", *rest ? rest : "bootonce-bootloader");

	fd = open(path, O_RDWR);
	if (fd < 0) {
		con_printf("bcb: open %s errno=%d\r\n", path, errno);
		return;
	}
	memset(old, 0, sizeof(old));
	if (pread(fd, old, 32, 0) < 0)
		con_printf("bcb: pread errno=%d\r\n", errno);
	con_printf("bcb: old command=\"%s\"\r\n", old);

	n = pwrite(fd, msg, sizeof(msg), 0);
	fsync(fd);
	con_printf("bcb: write %d ret=%d errno=%d\r\n", (int)sizeof(msg), (int)n,
		   errno);
	close(fd);

	if (n != (ssize_t)sizeof(msg))
		return;

	fd = open(path, O_RDONLY);
	if (fd < 0)
		return;
	memset(rb, 0, sizeof(rb));
	if (pread(fd, rb, 32, 0) > 0)
		con_printf("bcb: new command=\"%s\"\r\n", rb);
	close(fd);
}

/* ---------------- v255: rxflash —— 从串口收镜像并写进块设备 ----------------
 * 存在的理由：Odin 那条路要人手按键 + 拔插，ABL 又不认 misc 里的
 * bootonce-bootloader（v253 实测），所以干脆让内核自己刷自己：
 * 主机把 boot.img 直接灌进 /dev/sda21，reboot 就是新内核。
 *
 * 协议（主机侧 scripts/push_flash.ps1）：
 *   host: "rxflash <dev> <bytes>\r"
 *   dev : "RDY\r"
 *   host: 每 32KB 一块，发完等 1 字节 'K'
 *   dev : 收满 → fsync → 丢页缓存 → 逐块回读比对 → 打印 OK / 差异偏移
 * 分块应答是为了背压：tty 的 flip buffer 满了会静默丢字节，没有应答就
 * 无法分辨"慢"和"丢"。
 */
#define RX_CHUNK	32768
#define RX_IO		1048576	/* 写盘/回读的单次块大小 */

static int con_wait_readable(int ms)
{
	fd_set rf;
	struct timeval tv;

	FD_ZERO(&rf);
	FD_SET(con_fd, &rf);
	tv.tv_sec = ms / 1000;
	tv.tv_usec = (ms % 1000) * 1000;
	return select(con_fd + 1, &rf, NULL, NULL, &tv);
}

static void cmd_rxflash(const char *a)
{
	char path[64], ack = 'K';
	const char *rest;
	char *end;
	unsigned long bytes, got = 0, off, acks = 0;
	unsigned char *buf, *rb;
	time_t t0;
	ssize_t n;
	int fd, i;

	if (bq_split_dev(a, path, sizeof(path), &rest)) {
		con_puts("usage: rxflash <dev> <bytes>\r\n");
		return;
	}
	bytes = strtoul(rest, &end, 0);
	if (!bytes || bytes > (768UL << 20)) {
		con_puts("rxflash: bad length\r\n");
		return;
	}

	buf = mmap(NULL, bytes, PROT_READ | PROT_WRITE,
		   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	rb = mmap(NULL, RX_IO, PROT_READ | PROT_WRITE,
		  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (buf == MAP_FAILED || rb == MAP_FAILED) {
		con_printf("rxflash: mmap %lu fail errno=%d\r\n", bytes, errno);
		return;
	}

	con_printf("rxflash: %s %lu bytes\r\n", path, bytes);
	con_puts("RDY\r\n");

	t0 = time(NULL);
	while (got < bytes) {
		unsigned long want = bytes - got;

		if (want > RX_CHUNK)
			want = RX_CHUNK;
		if (con_wait_readable(8000) <= 0) {
			con_printf("rxflash: timeout, got %lu/%lu\r\n", got, bytes);
			munmap(buf, bytes);
			munmap(rb, RX_IO);
			return;
		}
		n = read(con_fd, buf + got, want);
		if (n < 0) {
			if (errno == EAGAIN || errno == EINTR)
				continue;
			con_printf("rxflash: read errno=%d\r\n", errno);
			munmap(buf, bytes);
			munmap(rb, RX_IO);
			return;
		}
		if (n == 0)
			continue;
		got += n;
		while ((acks + 1) * RX_CHUNK <= got &&
		       (acks + 1) * RX_CHUNK < bytes) {
			con_write(&ack, 1);
			acks++;
		}
	}
	con_puts("RXD\r\n");

	fd = open(path, O_RDWR);
	if (fd < 0) {
		con_printf("rxflash: open %s errno=%d\r\n", path, errno);
		munmap(buf, bytes);
		munmap(rb, RX_IO);
		return;
	}

	for (off = 0; off < bytes; off += RX_IO) {
		unsigned long len = bytes - off;

		if (len > RX_IO)
			len = RX_IO;
		n = pwrite(fd, buf + off, len, (off_t)off);
		if (n != (ssize_t)len) {
			con_printf("rxflash: write fail off=%lu ret=%d errno=%d\r\n",
				   off, (int)n, errno);
			close(fd);
			munmap(buf, bytes);
			munmap(rb, RX_IO);
			return;
		}
		if ((off / RX_IO) % 16 == 15) {
			con_puts(".");
		}
	}
	fsync(fd);
	/* 关键：不丢页缓存的话，"回读"读的是自己刚写的内存，等于没验。 */
	if (ioctl(fd, BLKFLSBUF, 0) != 0)
		con_printf("rxflash: BLKFLSBUF errno=%d\r\n", errno);
	con_puts("WROTE\r\n");

	for (off = 0; off < bytes; off += RX_IO) {
		unsigned long len = bytes - off;

		if (len > RX_IO)
			len = RX_IO;
		n = pread(fd, rb, len, (off_t)off);
		if (n != (ssize_t)len) {
			con_printf("rxflash: readback fail off=%lu ret=%d\r\n",
				   off, (int)n);
			break;
		}
		for (i = 0; i < (int)len; i++) {
			if (rb[i] != buf[off + i]) {
				con_printf("rxflash: MISMATCH at %lu (%02x != %02x)\r\n",
					   off + i, rb[i], buf[off + i]);
				off = bytes;
				break;
			}
		}
		if (off == bytes) {
			close(fd);
			munmap(buf, bytes);
			munmap(rb, RX_IO);
			return;
		}
	}
	close(fd);
	if (off >= bytes)
		con_printf("rxflash: OK %lu bytes verified in %lds\r\n", bytes,
			   (long)(time(NULL) - t0));
	munmap(buf, bytes);
	munmap(rb, RX_IO);
}

/* grep <pat> <path>：只打印匹配行。给 /proc/interrupts、clk_summary 这种
 * 一眼看不完的文件用，比 cat 的 400 字节截断实用得多。 */
static void cmd_grep(const char *a)
{
	static char buf[4096];
	char pat[24];
	const char *p = a, *q;
	char *line, *nl;
	int n, fd, i;

	while (*p == ' ')
		p++;
	q = strchr(p, ' ');
	if (!q) {
		con_puts("usage: grep <pat> <path>\r\n");
		return;
	}
	i = (int)(q - p);
	if (i > (int)sizeof(pat) - 1)
		i = (int)sizeof(pat) - 1;
	memcpy(pat, p, i);
	pat[i] = 0;
	while (*q == ' ')
		q++;
	fd = open(q, O_RDONLY);
	if (fd < 0) {
		con_printf("grep: %s fail\r\n", q);
		return;
	}
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0) {
		con_puts("(empty)\r\n");
		return;
	}
	buf[n] = 0;
	line = buf;
	while (line && *line) {
		nl = strchr(line, '\n');
		if (nl)
			*nl = 0;
		if (strstr(line, pat))
			con_printf("%s\r\n", line);
		line = nl ? nl + 1 : NULL;
	}
}

/* grepk <pat>：在 /dev/kmsg 环里从头扫一遍，打印所有含 pat 的记录。
 * 存在的理由：cmd_log 固定只读前 40 条，而 UFS/USB 的报错在启动后段，
 * 靠 log 永远看不到 —— v250 之前一直卡在这个盲区上。
 * 记录数上千也照扫，命中封顶 30 条以免刷爆串口。 */
static void cmd_grepk(const char *a)
{
	static char b[512];
	char pat[32];
	const char *p = a;
	int fd, n, hits = 0, recs = 0;
	size_t i, len;

	while (*p == ' ')
		p++;
	len = strlen(p);
	while (len && (p[len - 1] == ' ' || p[len - 1] == '\r'))
		len--;
	if (!len) {
		con_puts("usage: grepk <pat>\r\n");
		return;
	}
	if (len > sizeof(pat) - 1)
		len = sizeof(pat) - 1;
	memcpy(pat, p, len);
	pat[len] = 0;

	fd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK);
	if (fd < 0) {
		con_puts("kmsg open fail\r\n");
		return;
	}
	while (recs < 8000 && hits < 30) {
		n = read(fd, b, sizeof(b) - 1);
		if (n <= 0)
			break;
		recs++;
		b[n] = 0;
		if (strstr(b, pat)) {
			con_puts(b);
			if (b[n - 1] != '\n')
				con_puts("\r\n");
			hits++;
		}
	}
	close(fd);
	con_printf("grepk %s: %d hit / %d rec\r\n", pat, hits, recs);
}

/* bqlog：把内核侧的 /proc/bqlog 整段打出来。
 * 存在的理由：printk 这条路在启动早期就断了（/dev/kmsg 里只有 78 条），
 * cat 又有 400 字节的上限，所以内核自己记的那本账要单独读。 */
static void cmd_bqlog(void)
{
	static char buf[4096];
	int fd, off = 0, n;

	fd = open("/proc/bqlog", O_RDONLY);
	if (fd < 0) {
		con_puts("bqlog: open fail\r\n");
		return;
	}
	while (off < (int)sizeof(buf) - 1) {
		n = read(fd, buf + off, sizeof(buf) - 1 - off);
		if (n <= 0)
			break;
		off += n;
	}
	close(fd);
	buf[off] = 0;
	if (!off) {
		con_puts("(bqlog empty)\r\n");
		return;
	}
	con_puts(buf);
	if (buf[off - 1] != '\n')
		con_puts("\r\n");
}

/* w <path> <text>：往 /sys、/proc 写字符串。
 * 这是唯一一条可能"写下去就回不来"的命令（比如把 cpu1 上线），
 * 所以它自己会先把结果打出来，再返回；卡在 write 里就是实验结论本身。 */
static void cmd_w(const char *a)
{
	char path[96], val[64];
	const char *p = a, *q;
	int fd, r, e, i;

	while (*p == ' ')
		p++;
	q = strchr(p, ' ');
	if (!q) {
		con_puts("usage: w <path> <text>\r\n");
		return;
	}
	i = (int)(q - p);
	if (i > (int)sizeof(path) - 1)
		i = (int)sizeof(path) - 1;
	memcpy(path, p, i);
	path[i] = 0;
	while (*q == ' ')
		q++;
	snprintf(val, sizeof(val), "%s", q);

	fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	con_printf("w: %s <- %s ...\r\n", path, val);
	errno = 0;
	if (fd < 0) {
		/* v293: 原来不查 fd，open 失败就 write(-1) 报 EBADF，
		 * 把真正的失败原因（比如 sysfs 只读/不存在）盖掉了。 */
		con_printf("w: open ret=-1 errno=%d\r\n", errno);
		return;
	}
	r = write(fd, val, strlen(val));
	e = errno;
	close(fd);
	con_printf("w: ret=%d errno=%d\r\n", r, e);
}

/* v300: mnt <dev> <dir> [ro]  —— initramfs 里没有 mount(8)，直接 mount(2)。
 * 用来验证现有 Android 分区能不能挂进来（不格式化、不动分区表），
 * 后面把 Debian 的 squashfs 放在里面。
 * fstype 先试 ext4，不行再试 f2fs/squashfs。 */
static void cmd_mnt(const char *a)
{
	char dev[64], dir[64], mode[8] = "";
	const char *fstypes[] = { "ext4", "f2fs", "squashfs", NULL };
	unsigned long flags = 0;
	int i, r;
	size_t dl;

	if (sscanf(a, "%63s %63s %7s", dev, dir, mode) < 2) {
		con_puts("usage: mnt <dev> <dir> [ro]\r\n");
		return;
	}
	mkdir(dir, 0755);
	if (!strcmp(mode, "ro"))
		flags = MS_RDONLY;
	for (i = 0; fstypes[i]; i++) {
		errno = 0;
		r = mount(dev, dir, fstypes[i], flags, NULL);
		if (r == 0) {
			con_printf("mnt: %s -> %s (%s%s)\r\n", dev, dir, fstypes[i],
				   flags ? ",ro" : "");
			return;
		}
	}
	dl = strlen(dir);
	con_printf("mnt: %s -> %s failed errno=%d\r\n", dev, dir, errno);
	(void)dl;
}

static void cmd_umnt(const char *a)
{
	char dir[64];

	if (sscanf(a, "%63s", dir) != 1) {
		con_puts("usage: umnt <dir>\r\n");
		return;
	}
	errno = 0;
	if (umount(dir) == 0)
		con_printf("umnt: %s ok\r\n", dir);
	else
		con_printf("umnt: %s errno=%d\r\n", dir, errno);
}

/* v300: statfs，报某目录所在文件系统的总量/可用（MB）。 */
static void cmd_df(const char *a)
{
	char dir[64] = "/";
	struct statfs s;
	unsigned long long mb = 1024ULL * 1024ULL;

	if (a) {
		while (*a == ' ')
			a++;
		if (*a)
			snprintf(dir, sizeof(dir), "%s", a);
	}
	if (statfs(dir, &s) != 0) {
		con_printf("df: %s errno=%d\r\n", dir, errno);
		return;
	}
	con_printf("df: %s total=%lluMB free=%lluMB bsize=%ld\r\n", dir,
		   (unsigned long long)s.f_blocks * s.f_bsize / mb,
		   (unsigned long long)s.f_bfree * s.f_bsize / mb, (long)s.f_bsize);
}

static void cmd_ls(const char *a)
{
	DIR *d;
	struct dirent *de;
	int col = 0;

	while (a && *a == ' ')
		a++;
	if (!a || !*a)
		a = "/";
	d = opendir(a);
	if (!d) {
		con_printf("ls: %s fail\r\n", a);
		return;
	}
	while ((de = readdir(d))) {
		int n = strlen(de->d_name);

		if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
			continue;
		if (col + n > 68) {
			con_puts("\r\n");
			col = 0;
		}
		con_printf("%s ", de->d_name);
		col += n + 1;
	}
	closedir(d);
	con_puts("\r\n");
}

static void cmd_log(void)
{
	char b[256];
	int fd, i;

	fd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK);
	if (fd < 0) {
		con_puts("kmsg open fail\r\n");
		return;
	}
	for (i = 0; i < 40; i++) {
		int n = read(fd, b, sizeof(b) - 1);

		if (n <= 0)
			break;
		b[n] = 0;
		con_puts(b);
	}
	close(fd);
	if (!i)
		con_puts("(no new kmsg)\r\n");
}

static void cmd_help(void)
{
	con_puts("help st ev cat <path> dump <path> grep <pat> <path> grepk <pat> bqlog "
		 "ls <path> reg <hex off> mem <hex addr> [len] "
		 "w <path> <text> log "
		 "blkr <dev> <off> <len> blkw <dev> <off> <hex> bcb <dev> [cmd] "
		 "rxflash <dev> <bytes> flashboot <path>|reboot <path> ufsstat "
		 "i2c [r|w <bus> <reg> [val]] i2c s <bus> muic [w <reg> <val>] "
		 "muicsw usb|open|uart|edge bat [mode <hex>] gov blank 0|1 "
		 "fill <hexcolor> [addr] vt dmesg [pat] "
		 "rw <hex addr> [len] ww <hex addr> <hex val> "
		 "reboot\r\n");
}

/* ---------------- v261: I2C 现场工具 ----------------
 * 原厂 dtbo 里 MUIC 是 sm5504@14（I2C 地址 0x14）。主线没有它的驱动，
 * 先用最原始的方式把总线摸清楚：
 *   i2c                      扫 /dev/i2c-*，看谁在 0x14 有应答
 *   i2c r <bus> <reg>        读 0x14 的寄存器
 *   i2c w <bus> <reg> <val>  写 0x14 的寄存器并回读
 */
struct bq_i2c_msg { unsigned short addr, flags, len; unsigned char *buf; };
struct bq_i2c_rdwr { struct bq_i2c_msg *msgs; unsigned int nmsgs; };
#define BQ_I2C_RDWR	0x0707
#define BQ_MUIC_ADDR	0x14

static int bq_i2c_rd(int bus, int addr, int reg, unsigned char *v)
{
	char path[32];
	unsigned char rb = (unsigned char)reg;
	struct bq_i2c_msg m[2];
	struct bq_i2c_rdwr d;
	int fd, r;

	snprintf(path, sizeof(path), "/dev/i2c-%d", bus);
	fd = open(path, O_RDWR);
	if (fd < 0)
		return -1;
	m[0].addr = addr; m[0].flags = 0; m[0].len = 1; m[0].buf = &rb;
	m[1].addr = addr; m[1].flags = 1; m[1].len = 1; m[1].buf = v;
	d.msgs = m; d.nmsgs = 2;
	r = ioctl(fd, BQ_I2C_RDWR, &d);
	close(fd);
	if (r < 0)
		return -errno;
	return r == 2 ? 0 : -5;
}

static int bq_i2c_wr(int bus, int addr, int reg, int val)
{
	char path[32];
	unsigned char b[2];
	struct bq_i2c_msg m[1];
	struct bq_i2c_rdwr d;
	int fd, r;

	snprintf(path, sizeof(path), "/dev/i2c-%d", bus);
	fd = open(path, O_RDWR);
	if (fd < 0)
		return -1;
	b[0] = (unsigned char)reg; b[1] = (unsigned char)val;
	m[0].addr = addr; m[0].flags = 0; m[0].len = 2; m[0].buf = b;
	d.msgs = m; d.nmsgs = 1;
	r = ioctl(fd, BQ_I2C_RDWR, &d);
	close(fd);
	if (r < 0)
		return -errno;
	return r == 1 ? 0 : -5;
}

/* v269: 任意长度的块写/块读 —— MUIC 邮箱命令要一次写 [reg][opcode][data]，
 * 用两字节的 bq_i2c_wr 拆开发是两笔事务，固件不一定认。 */
static int bq_i2c_wr_raw(int bus, int addr, const unsigned char *b, int n)
{
	char path[32];
	struct bq_i2c_msg m[1];
	struct bq_i2c_rdwr d;
	int fd, r;

	snprintf(path, sizeof(path), "/dev/i2c-%d", bus);
	fd = open(path, O_RDWR);
	if (fd < 0)
		return -1;
	m[0].addr = addr; m[0].flags = 0; m[0].len = (unsigned short)n;
	m[0].buf = (unsigned char *)b;
	d.msgs = m; d.nmsgs = 1;
	r = ioctl(fd, BQ_I2C_RDWR, &d);
	close(fd);
	if (r < 0)
		return -errno;
	return r == 1 ? 0 : -5;
}

static int bq_i2c_rd_raw(int bus, int addr, int reg, unsigned char *b, int n)
{
	char path[32];
	unsigned char rb = (unsigned char)reg;
	struct bq_i2c_msg m[2];
	struct bq_i2c_rdwr d;
	int fd, r;

	snprintf(path, sizeof(path), "/dev/i2c-%d", bus);
	fd = open(path, O_RDWR);
	if (fd < 0)
		return -1;
	m[0].addr = addr; m[0].flags = 0; m[0].len = 1; m[0].buf = &rb;
	m[1].addr = addr; m[1].flags = 1; m[1].len = (unsigned short)n; m[1].buf = b;
	d.msgs = m; d.nmsgs = 2;
	r = ioctl(fd, BQ_I2C_RDWR, &d);
	close(fd);
	if (r < 0)
		return -errno;
	return r == 2 ? 0 : -5;
}

static void cmd_i2c(char *a)
{
	int bus, reg, val, i, addr;
	unsigned char v;

	while (*a == ' ')
		a++;
	if (*a == 's') {			/* 扫一条总线上的所有 7 位地址 */
		int lo = 0x08, hi = 0x77, n = 0;

		n = sscanf(a + 1, "%d %x %x", &bus, &lo, &hi);
		if (n < 1) {
			con_puts("? i2c s <bus> [lo] [hi]\r\n");
			return;
		}
		con_printf("i2c scan b%d %02x..%02x\r\n", bus, lo, hi);
		for (addr = lo; addr <= hi; addr++) {
			v = 0;
			if (!bq_i2c_rd(bus, addr, 0x00, &v))
				con_printf("i2c b%d ack %02x = %02x\r\n",
					   bus, addr, v);
		}
		con_puts("i2c scan done\r\n");
		return;
	}
	if (*a == 'r' || *a == 'w') {
		int n;
		char op = *a;

		addr = BQ_MUIC_ADDR;
		val = 0;
		if (op == 'r') {
			n = sscanf(a + 1, "%d %x %x", &bus, &reg, &addr);
			if (n < 2) {
				con_puts("? i2c r <bus> <reg> [addr]\r\n");
				return;
			}
			if (n < 3)
				addr = BQ_MUIC_ADDR;
			v = 0xee;
			i = bq_i2c_rd(bus, addr, reg, &v);
			if (i)
				con_printf("i2c b%d a%02x r%02x ERR %d\r\n",
					   bus, addr, reg, -i);
			else
				con_printf("i2c b%d a%02x r%02x = %02x\r\n",
					   bus, addr, reg, v);
		} else {
			n = sscanf(a + 1, "%d %x %x %x", &bus, &reg, &val,
				   &addr);
			if (n < 3) {
				con_puts("? i2c w <bus> <reg> <val> [addr]\r\n");
				return;
			}
			if (n < 4)
				addr = BQ_MUIC_ADDR;
			i = bq_i2c_wr(bus, addr, reg, val);
			con_printf("i2c b%d a%02x w%02x=%02x ret=%d",
				   bus, addr, reg, val, i);
			v = 0xee;
			if (!bq_i2c_rd(bus, addr, reg, &v))
				con_printf(" rb=%02x", v);
			con_puts("\r\n");
		}
		return;
	}

	for (bus = 0; bus < 12; bus++) {
		char path[32];

		snprintf(path, sizeof(path), "/dev/i2c-%d", bus);
		if (access(path, F_OK))
			continue;
		v = 0;
		i = bq_i2c_rd(bus, BQ_MUIC_ADDR, 0x00, &v);
		if (i) {
			con_printf("i2c b%d a14: no ack (%d)\r\n", bus, -i);
			continue;
		}
		{
			unsigned char v1 = 0, v2 = 0;

			bq_i2c_rd(bus, BQ_MUIC_ADDR, 0x01, &v1);
			bq_i2c_rd(bus, BQ_MUIC_ADDR, 0x02, &v2);
			con_printf("i2c b%d a14: 00=%02x 01=%02x 02=%02x\r\n",
				   bus, v, v1, v2);
		}
	}
}

/* v267: MUIC 现场工具。这块板子的 MUIC 不在 0x14（sm5504 没人应答），
 * 而是 max77705 内部那一份（0x66，实测 ack）。整条 0x00..0x1f 打一张表，
 * 一屏看完；w 只用于把 D+/D- 切给 AP。 */
#define BQ_MUIC_BUS	4
#define BQ_MUIC_MAX	0x66

static void cmd_muic(char *a)
{
	int reg, val, n, i;
	unsigned char v;

	while (a && *a == ' ')
		a++;
	if (a && *a == 'w') {
		n = sscanf(a + 1, "%x %x", &reg, &val);
		if (n < 2) {
			con_puts("? muic w <reg> <val>\r\n");
			return;
		}
		i = bq_i2c_wr(BQ_MUIC_BUS, BQ_MUIC_MAX, reg, val);
		con_printf("muic w%02x=%02x ret=%d", reg, val, i);
		v = 0xee;
		if (!bq_i2c_rd(BQ_MUIC_BUS, BQ_MUIC_MAX, reg, &v))
			con_printf(" rb=%02x", v);
		con_puts("\r\n");
		return;
	}
	for (reg = 0; reg < 0x20; reg++) {
		v = 0;
		if (bq_i2c_rd(BQ_MUIC_BUS, BQ_MUIC_MAX, reg, &v))
			con_printf("%02x:-- ", reg);
		else
			con_printf("%02x:%02x ", reg, v);
		if ((reg & 7) == 7)
			con_puts("\r\n");
	}
}

/* fix3z19: dump <path> —— 整个文件读出来（cat 只有 400 字节 / grep 只有 4KB） */
static void cmd_dump(const char *a)
{
	static char buf[24576];
	const char *p = a;
	char *line, *nl;
	int fd, off = 0, n;

	while (p && *p == ' ')
		p++;
	if (!p || !*p) {
		con_puts("usage: dump <path>\r\n");
		return;
	}
	fd = open(p, O_RDONLY);
	if (fd < 0) {
		con_printf("dump: %s fail\r\n", p);
		return;
	}
	while (off < (int)sizeof(buf) - 1) {
		n = (int)read(fd, buf + off, sizeof(buf) - 1 - off);
		if (n <= 0)
			break;
		off += n;
	}
	close(fd);
	buf[off] = 0;
	line = buf;
	while (line < buf + off) {
		nl = strchr(line, '\n');
		if (nl)
			*nl = 0;
		con_printf("%s\r\n", line);
		if (!nl)
			break;
		line = nl + 1;
	}
}

static void con_run_line(void)
{
	char *p = con_line;

	con_line[con_len] = 0;
	con_len = 0;
	con_puts("\r\n");
	while (*p == ' ')
		p++;
	if (!*p)
		goto prompt;

	if (!strncmp(p, "help", 4) && (!p[4] || p[4] == ' ')) {
		cmd_help();
	} else if (!strncmp(p, "st", 2) && (!p[2] || p[2] == ' ')) {
		cmd_st();
	} else if (!strncmp(p, "ev", 2) && (!p[2] || p[2] == ' ')) {
		cmd_ev();
	} else if (!strncmp(p, "cat ", 4)) {
		cmd_cat(p + 4);
	} else if (!strncmp(p, "mnt ", 4)) {
		cmd_mnt(p + 4);
	} else if (!strncmp(p, "boot", 4) && (!p[4] || p[4] == ' ')) {
		cmd_boot(p + 4);
	} else if (!strncmp(p, "stay", 4) && (!p[4] || p[4] == ' ')) {
		/* v307: 自动启动的逃生门。等待窗口由 /data/boot-delay 配置（默认 0），
		 * 窗口内敲 stay 就停在本控制台，不再切 Debian（便于刷机/排障）。 */
		wr("/tmp/stay", "1");
		con_puts("stay: auto-boot cancelled for this boot\r\n");
	} else if (!strncmp(p, "umnt ", 5)) {
		cmd_umnt(p + 5);
	} else if (!strncmp(p, "df", 2) && (!p[2] || p[2] == ' ')) {
		cmd_df(p + 2);
	} else if (!strncmp(p, "grepk ", 6)) {
		cmd_grepk(p + 6);
	} else if (!strncmp(p, "dump ", 5)) {
		cmd_dump(p + 5);
	} else if (!strncmp(p, "bqlog", 5) && (!p[5] || p[5] == ' ')) {
		cmd_bqlog();
	} else if (!strncmp(p, "grep ", 5)) {
		cmd_grep(p + 5);
	} else if (!strncmp(p, "ls", 2) && (!p[2] || p[2] == ' ')) {
		cmd_ls(p + 2);
	} else if (!strncmp(p, "reg ", 4)) {
		cmd_reg(p + 4);
	} else if (!strncmp(p, "mem ", 4)) {
		cmd_mem(p + 4);
	} else if (!strncmp(p, "muic", 4) && (!p[4] || p[4] == ' ')) {
		cmd_muic(p + 4);
	} else if (!strncmp(p, "muicsw", 6) && (!p[6] || p[6] == ' ')) {
		cmd_muicsw(p + 6);
	} else if (!strncmp(p, "bat", 3) && (!p[3] || p[3] == ' ')) {
		cmd_bat(p + 3);
	} else if (!strncmp(p, "gov", 3) && (!p[3] || p[3] == ' ')) {
		cmd_gov(p + 3);
	} else if (!strncmp(p, "blank", 5) && (!p[5] || p[5] == ' ')) {
		cmd_blank(p + 5);
	} else if (!strncmp(p, "fill", 4) && (!p[4] || p[4] == ' ')) {
		cmd_fill(p + 4);
	} else if (!strncmp(p, "vt", 2) && (!p[2] || p[2] == ' ')) {
		cmd_vt(p + 2);
	} else if (!strncmp(p, "dmesg", 5) && (!p[5] || p[5] == ' ')) {
		cmd_dmesg(p + 5);
	} else if (!strncmp(p, "rw ", 3)) {
		cmd_rw(p + 3);
	} else if (!strncmp(p, "ww ", 3)) {
		cmd_ww(p + 3);
	} else if (!strncmp(p, "blkr ", 5)) {
		cmd_blkr(p + 5);
	} else if (!strncmp(p, "blkw ", 5)) {
		cmd_blkw(p + 5);
	} else if (!strncmp(p, "flashboot", 9) && (!p[9] || p[9] == ' ')) {
		cmd_flashboot(p + 9);
	} else if (!strncmp(p, "ufsstat", 7) && (!p[7] || p[7] == ' ')) {
		cmd_ufsstat(p + 7);
	} else if (!strncmp(p, "bcb", 3) && (!p[3] || p[3] == ' ')) {
		cmd_bcb(p + 3);
	} else if (!strncmp(p, "rxflash ", 8)) {
		cmd_rxflash(p + 8);
	} else if (!strncmp(p, "i2c", 3) && (!p[3] || p[3] == ' ')) {
		cmd_i2c(p + 3);
	} else if (!strncmp(p, "w ", 2)) {
		cmd_w(p + 2);
	} else if (!strncmp(p, "log", 3) && (!p[3] || p[3] == ' ')) {
		cmd_log();
	} else if (!strncmp(p, "reboot", 6)) {
		con_puts("rebooting\r\n");
		sync();
		reboot(RB_AUTOBOOT);
	} else {
		con_puts("? type 'help'\r\n");
	}

prompt:
	con_puts("bq> ");
}

static int con_open(void)
{
	int fd, i;

	for (i = 0; i < 40; i++) {
		fd = open(g_con_dev, O_RDWR | O_NOCTTY | O_NONBLOCK);
		if (fd >= 0)
			return fd;
		usleep(50000);
	}
	/* v302: the composite may rebuild the ACM under another name; if the
	 * primary node is gone, take whatever gadget serial actually exists. */
	if (!strcmp(g_con_dev, "/dev/ttyGS0")) {
		static const char *alt[] = { "/dev/ttyGS1", "/dev/ttyGS2",
					     "/dev/ttyACM0" };
		for (i = 0; i < 3; i++) {
			fd = open(alt[i], O_RDWR | O_NOCTTY | O_NONBLOCK);
			if (fd >= 0) {
				g_con_dev = alt[i];
				return fd;
			}
		}
	}
	return -1;
}

/* raw：关掉 line discipline 的回显和 CR/LF 转换，回显由我们自己画 */
static void con_set_raw(int fd)
{
	struct termios tio;

	if (tcgetattr(fd, &tio) != 0)
		return;
	tio.c_iflag &= ~(IGNBRK | BRKINT | PARMRK | ISTRIP |
			 INLCR | IGNCR | ICRNL | IXON);
	tio.c_oflag &= ~OPOST;
	tio.c_lflag &= ~(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
	tio.c_cflag &= ~(CSIZE | PARENB);
	tio.c_cflag |= CS8;
	tio.c_cc[VMIN] = 1;
	tio.c_cc[VTIME] = 0;
	tcsetattr(fd, TCSANOW, &tio);
}

static void con_drop(void)
{
	if (con_fd >= 0)
		close(con_fd);
	con_fd = -1;
	con_len = 0;
}

/* v300: a USB ACM tty that was deleted and re-created keeps select() quiet
 * forever, so the old fd never reports hangup.  Compare the fd's rdev/inode
 * with the device node every couple of seconds and reopen when they differ.
 */
static int con_same_dev(int fd)
{
	struct stat a, b;

	if (fd < 0)
		return 0;
	if (fstat(fd, &a) != 0)
		return 0;
	if (stat(g_con_dev, &b) != 0)
		return 0;
	return a.st_rdev == b.st_rdev && a.st_ino == b.st_ino;
}

/* v301: one-byte heartbeat.  If the tty is gone the write fails and the
 * console is torn down instead of sitting on a dead fd forever.
 */
static int con_ping(void)
{
	char c = '.';
	ssize_t r;

	if (con_fd < 0)
		return -1;
	r = write(con_fd, &c, 1);
	if (r == 1)
		return 0;
	if (r < 0 && (errno == EAGAIN || errno == EINTR))
		return 0;
	return -1;
}


/* v303: NCM command server.  The USB ACM console keeps wedging when the UDC is
 * rebound, so stop depending on it: listen on 169.254.55.1:2323 and accept
 *   CMD <line>            run the normal console command
 *   PUT <path> <bytes>    stream exactly <bytes> into <path>, then reply OK
 * That makes reflashing a pure host-side operation over NCM (~50 MB/s).
 */
static int netd_readline(int fd, char *out, int cap)
{
	int n = 0;
	char c;

	while (n < cap - 1) {
		if (read(fd, &c, 1) != 1)
			return -1;
		if (c == '\n')
			break;
		if (c != '\r')
			out[n++] = c;
	}
	out[n] = 0;
	return n;
}

static void netd_put(int fd, char *args)
{
	char *sp = strchr(args, ' ');
	unsigned long long want = 0, got = 0;
	char buf[65536];
	int outf;

	if (!sp)
		return;
	*sp++ = 0;
	want = strtoull(sp, NULL, 10);
	outf = open(args, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (outf < 0) {
		dprintf(fd, "ERR open %s\n", args);
		return;
	}
	while (got < want) {
		ssize_t r = read(fd, buf, sizeof(buf));

		if (r <= 0)
			break;
		if (write(outf, buf, r) != r) {
			dprintf(fd, "ERR write at %llu\n", got);
			close(outf);
			return;
		}
		got += r;
	}
	fsync(outf);
	close(outf);
	dprintf(fd, "OK %llu\n", got);
}

static void netd_serve(int c)
{
	char line[256];

	g_net_fd = c;
	g_con_mute = 1;		/* 屏和 ACM 都已经不可靠，别再往 tty 里挤 */
	if (netd_readline(c, line, sizeof(line)) < 0)
		return;
	if (!strncmp(line, "PING", 4)) {
		write(c, "PONG\n", 5);
		return;
	}
	if (!strncmp(line, "PUT ", 4)) {
		netd_put(c, line + 4);
	} else if (!strncmp(line, "CMD ", 4)) {
		snprintf(con_line, sizeof(con_line), "%s", line + 4);
		con_len = strlen(con_line);
		/* fix3z26: 屏上命令行——命令回显 + 提示符也画上屏 */
		screen_printf("bq> %s\r\n", con_line);
		con_run_line();
		write(c, "\n.\n", 3);
		screen_puts("bq> ");
	} else {
		write(c, "ERR cmd\n", 8);
	}
}

static void netd_on_alarm(int sig)
{
	static const char m[] = "TIMEOUT\n";

	(void)sig;
	if (g_net_fd >= 0)
		write(g_net_fd, m, sizeof(m) - 1);
	_exit(9);
}

/* fix3z12: 一条命的 netd 一旦某条命令卡住，监听套接字还在、accept 却永远不回来，
 * 主机侧看到的就是"连得上、没响应、几分钟后变超时"，整台机器就此失联。
 * 现在 acceptor 只做 accept+fork+reap，每条连接一个子进程并挂 alarm。 */
static void netd_loop(void)
{
	int ls, one = 1;
	struct sockaddr_in a;

	ls = socket(AF_INET, SOCK_STREAM, 0);
	if (ls < 0) {
		klog("BQNET socket errno=%d\n", errno);
		return;
	}
	setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	memset(&a, 0, sizeof(a));
	a.sin_family = AF_INET;
	a.sin_addr.s_addr = htonl(INADDR_ANY);
	a.sin_port = htons(2323);
	if (bind(ls, (struct sockaddr *)&a, sizeof(a)) < 0 ||
	    listen(ls, 16) < 0) {
		klog("BQNET bind/listen errno=%d\n", errno);
		close(ls);
		return;
	}
	g_netd_pid = (int)getpid();
	klog("BQNET listening 2323 pid=%d\n", g_netd_pid);
	screen_puts("\r\nbq> ");	/* fix3z26: 开机结束后屏上留一个命令行提示符 */
	for (;;) {
		int c, kid;

		while (waitpid(-1, NULL, WNOHANG) > 0)
			;
		c = accept(ls, NULL, NULL);
		if (c < 0) {
			if (errno == EINTR)
				continue;
			usleep(200000);
			continue;
		}
		kid = fork();
		if (kid == 0) {
			close(ls);
			signal(SIGALRM, netd_on_alarm);
			alarm(600);
			netd_serve(c);
			_exit(0);
		}
		if (kid < 0)
			netd_serve(c);	/* 退化路径：就地处理 */
		close(c);
	}
}

static void netd_spawn(void)
{
	int p = fork();

	if (p == 0) {
		netd_loop();
		_exit(0);
	}
	g_netd_pid = (p > 0) ? p : -1;
}


static int g_kmsg_fd = -1;

/* fix3z12: 内核日志的 BQ 行直接灌到 ACM —— 主机能读 COM10，TCP 死了也有眼睛。 */
static void kmsg_drain(void)
{
	char b[1024];
	int n;

	if (g_kmsg_fd < 0) {
		g_kmsg_fd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK);
		if (g_kmsg_fd < 0)
			return;
	}
	for (;;) {
		n = (int)read(g_kmsg_fd, b, sizeof(b) - 1);
		if (n <= 0)
			return;
		b[n] = 0;
		/* fix3z28: 只跳屏镜像（facility=2, prio 16..23）；klog 的 LOG_USER 留着 */
		if ((atoi(b) >> 3) == 2)
			continue;
		if (strstr(b, "BQ") || strstr(b, "bq_") || strstr(b, "bq:")) {
			char *semi = strchr(b, ';');

			con_write(semi ? semi + 1 : b, (int)strlen(semi ? semi + 1 : b));
		}
	}
}

static void console_run(void)
{
	char buf[512];
	char last_st[32] = "";
	int i, idle = 0, hb = 0, fails = 0;

	/* v247: 控制台不再依赖 usb_connect 那个进程。UDC 解绑/重绑会把
	 * /dev/ttyGS0 整个删掉重建（成了另一个设备，老 fd 立刻变死），
	 * 上一版就是死在这里：USB 枚举成功、控制台一声不响。现在每轮都
	 * 检查 fd，坏了就重开，跟 UDC 那摊事彻底解耦。
	 */
	for (;;) {
		fd_set rf;
		struct timeval tv;
		char st[48];
		int n;

		if (con_fd < 0) {
			con_fd = con_open();
			if (con_fd < 0) {
				if ((++fails % 20) == 1)
					klog("BQCON open %s failed\n", g_con_dev);
				usleep(500000);
				continue;
			}
			fails = 0;
			klog("BQCON open %s ok fd=%d\n", g_con_dev, con_fd);
			con_set_raw(con_fd);
			con_greet = 1;
			/* v283: 先清屏再打横幅。
			 * Linux 的 VT 会自己解释一小组 ANSI 序列（console_codes(4)），
			 * 所以 ESC[2J 清屏 + ESC[H 归位 对 /dev/tty1 是有效的；
			 * 早期启动日志已经被 ignore_loglevel 灌满一屏，不清掉
			 * 提示符就会压在日志尾巴上。
			 */
			if (strcmp(g_con_dev, "/dev/ttyGS0")) {
				con_puts("\033[2J\033[H");
				con_printf("== beyond1q mainline console I%d "
					   "(screen) == type 'help'\r\n", BQ_BUILD);
				con_puts("bq> ");
				con_greet = 0;
			}
		}

		/* 主机每次配好设备（插入/复位后）都重新打招呼（只对 USB 控制台） */
		st[0] = 0;
		if (!strcmp(g_con_dev, "/dev/ttyGS0"))
			rd_file(BQ_UDC_STATE, st, sizeof(st));
		if (st[0] && strcmp(st, last_st)) {
			snprintf(last_st, sizeof(last_st), "%s", st);
			if (!strcmp(st, "configured")) {
				con_greet = 1;
			}
		}

		FD_ZERO(&rf);
		FD_SET(con_fd, &rf);
		tv.tv_sec = 0;
		tv.tv_usec = 200000;
		n = select(con_fd + 1, &rf, NULL, NULL, &tv);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			con_drop();
			continue;
		}
		if (n == 0) {
			if (!strcmp(g_con_dev, "/dev/ttyGS0"))
				kmsg_drain();
			if (++idle >= 10) {	/* ~2 s of silence: is the node still ours? */
				idle = 0;
				if (!con_same_dev(con_fd))
					con_drop();
			}
			if (++hb >= 25) {	/* ~5 s: prove the fd still works */
				hb = 0;
				if (con_ping() < 0)
					con_drop();
			}
			continue;
		}
		hb = 0;
		n = read(con_fd, buf, sizeof(buf));
		if (n < 0) {
			if (errno == EAGAIN || errno == EINTR)
				continue;
			con_drop();
			continue;
		}
		/* v258: tty 被拔掉（hangup）时 read() 返回 0 而不是 -EAGAIN。
		 * 上一版在这里 continue，于是 select 永远报可读、永远读到 0，
		 * 控制台就此假死 —— 只要 gadget 重新枚举一次（我们自己为了
		 * 造掉线沿就会做），控制台就再也不响。改成按掉线处理，重开。
		 */
		if (n == 0) {
			con_drop();
			continue;
		}
		for (i = 0; i < n; i++) {
			unsigned char c = buf[i];

			if (con_greet &&
			    (c == '\r' || c == '\n' || (c >= 0x20 && c < 0x7f))) {
				con_greet = 0;
				con_printf("\r\n== beyond1q mainline console I%d "
					   "== type 'help'\r\n", BQ_BUILD);
				con_printf("usb: i2c mux=%d/2 muic ctrl1 %02x->%02x ok=%d "
					   "dsts=%08x\r\n",
					   g_i2c_mux_ok, g_muic_before, g_muic_after,
					   g_muic_ok, bq_dsts());
			}
			if (c == '\r' || c == '\n') {
				if (con_len)
					con_run_line();
				else
					con_puts("\r\nbq> ");
			} else if (c == 0x7f || c == 0x08) {
				if (con_len > 0) {
					con_len--;
					con_puts("\b \b");
				}
			} else if (c >= 0x20 && c < 0x7f) {
				if (con_len < (int)sizeof(con_line) - 1) {
					con_line[con_len++] = c;
					con_write((const char *)&c, 1);
				}
			}
		}
	}
}

static void console_run(void);
static int g_con_pid = -1;
static int g_con2_pid = -1;

/* v266: MUIC 所在那条 I2C（wrapper0 SE4）的两颗脚 —— gpio51/gpio52。
 * 实测：复位后它们的 TLMM ctl 都是 0x200（func=gpio, oe=1），主线没有
 * pinctrl 驱动去配它们，于是 geni-i2c 一访问就 errno=110（总线压根没动）。
 * 现场把它们改成 0x204（func=1=qup4, drive=2mA, bias=disable, oe=1）后，
 * 同一条总线立刻从 110 变成 6（NAK）—— 电气通了，只是没人应答。
 * 这里在控制台起来之前做一次，省得每次都手动 ww。
 */
static void bq_mux_usb_i2c(void)
{
	static const unsigned long ctl[2] = { 0x3d33000UL, 0x3d34000UL };
	int i, ok = 0;

	for (i = 0; i < 2; i++) {
		volatile unsigned int *p = con_map_rw(ctl[i], 4);

		if (!p)
			continue;
		*p = 0x204;
		if (*p == 0x204)
			ok++;
	}
	g_i2c_mux_ok = ok;
	plog("i2c_mux=%d/2\n", ok);
	klog("BQ_INIT i2c_mux=%d/2\n", ok);
}

/* ---------------- v269: max77705 真正的 MUIC 开关 ----------------
 * v268 之前所有写入都打在 0x66 上 —— 那是 max77705 的 PMIC/haptic 部分
 * （0x00 PMICID、0x01 PMICREV、0x02 MAINCTRL1、0x10/0x11 MCONFIG*），
 * 跟 D+/D- 一点关系都没有，所以怎么写都不动。
 * 真 MUIC 是同一颗芯片里的 USBC 固件，挂在独立 I2C 地址 0x25，而且控制它
 * 必须走"邮箱命令"，不能直接写寄存器（三星 drivers/muic/max77705-muic.c）：
 *   写：对 0x21 块写 [opcode][data...]，再写 0x41=0x00 触发
 *   读：从 0x51 块读回 [opcode][data...]
 *   COMMAND_CONTROL1_READ=0x05   COMMAND_CONTROL1_WRITE=0x06
 *   CONTROL1：COM_USB=0x09  COM_OPEN=0x3F  COM_UART=0x9B
 *   （bit7 NoBCComp / bit6 RCPS / bit5:3 D+ / bit2:0 D-；1=USB 3=UART 7=OPEN）
 * 实测：链路正常时 CONTROL1 读回 0x09；写 0x3F 后主机立刻掉线 —— 这就是
 * "开机不枚举、插拔一次就好"的真正开关。物理插拔之所以有效，是因为芯片在
 * VBUS 插入沿自己把它切到 0x09；冷启动没有这个沿，它就一直是别的值。
 */
#define BQ_USBC_ADDR	0x25
#define BQ_OP_WR	0x21
#define BQ_OP_WR_END	0x41
#define BQ_OP_RD	0x51
#define BQ_OP_CTRL1_RD	0x05
#define BQ_OP_CTRL1_WR	0x06
#define BQ_COM_OPEN	0x3f
#define BQ_COM_USB	0x09
#define BQ_COM_UART	0x9b
#define BQ_DSTS_PA	0xa60c70cUL

static int bq_i2c_rd(int bus, int addr, int reg, unsigned char *v);
static int bq_i2c_wr(int bus, int addr, int reg, int val);
static int bq_i2c_wr_raw(int bus, int addr, const unsigned char *b, int n);
static int bq_i2c_rd_raw(int bus, int addr, int reg, unsigned char *b, int n);

static unsigned int bq_dsts(void)
{
	volatile unsigned int *p = con_map_rw(BQ_DSTS_PA, 4);

	return p ? *p : 0xffffffff;
}

/* fix3v: i2c 适配器号是动态分配的，不能假定 MUIC 一定在 /dev/i2c-4 */
static int g_muic_bus = BQ_MUIC_BUS;

/* 一条邮箱命令：可选 1 字节数据，然后写 0x41=0 触发 */
static int bq_muic_cmd(int op, int val)
{
	unsigned char b[3];
	unsigned char e[2] = { BQ_OP_WR_END, 0x00 };

	b[0] = BQ_OP_WR;
	b[1] = (unsigned char)op;
	if (val >= 0) {
		b[2] = (unsigned char)val;
		if (bq_i2c_wr_raw(g_muic_bus, BQ_USBC_ADDR, b, 3))
			return -1;
	} else {
		if (bq_i2c_wr_raw(g_muic_bus, BQ_USBC_ADDR, b, 2))
			return -1;
	}
	usleep(20000);
	return bq_i2c_wr_raw(g_muic_bus, BQ_USBC_ADDR, e, 2);
}

static int bq_muic_ctrl1(unsigned char *v)
{
	unsigned char r[2];
	int i, got = -1;

	if (bq_muic_cmd(BQ_OP_CTRL1_RD, -1))
		return -1;
	for (i = 0; i < 5; i++) {
		usleep(15000);
		if (!bq_i2c_rd_raw(g_muic_bus, BQ_USBC_ADDR, BQ_OP_RD, r, 2)) {
			*v = r[1];
			got = 0;
			if (r[0] == BQ_OP_CTRL1_RD)
				return 0;
		}
	}
	return got;
}

static int bq_muic_set(int val)
{
	if (bq_muic_cmd(BQ_OP_CTRL1_WR, val))
		return -1;
	usleep(30000);
	return 0;
}

static int bq_muic_find_bus(void)
{
	unsigned char v;
	int bus, old = g_muic_bus;

	for (bus = 0; bus < 12; bus++) {
		char p[32];

		snprintf(p, sizeof(p), "/dev/i2c-%d", bus);
		if (access(p, F_OK))
			continue;
		g_muic_bus = bus;
		if (!bq_muic_ctrl1(&v))
			return bus;
	}
	g_muic_bus = old;
	return -1;
}

/* 开机把 D+/D- 强制切给 AP。返回 g_muic_ok：
 *   1 = 本来就在 USB；2 = 一次写入就切过去了；3 = 靠 OPEN->USB 造沿切过去；
 *   0 = 写了但读回来不是 0x09（留给横幅和 muicsw 排查）
 */
static void bq_muic_boot(void)
{
	unsigned char v = 0xff;
	int i;

	if (g_i2c_mux_ok != 2) {
		plog("muic skip mux=%d\n", g_i2c_mux_ok);
		klog("BQ_INIT muic skip mux=%d\n", g_i2c_mux_ok);
		return;
	}
	{
		int b = bq_muic_find_bus();

		klog("BQ_INIT muic bus=%d\n", b);
		if (b < 0)
			return;
	}
	for (i = 0; i < 8; i++) {	/* USBC 固件上电要时间，读不到就重试 */
		if (!bq_muic_ctrl1(&v))
			break;
		usleep(40000);
	}
	g_muic_before = v;
	if (v == BQ_COM_USB) {
		g_muic_ok = 1;
		g_muic_after = v;
		klog("BQ_INIT muic ok=1 ctrl1=%02x\n", v);
		return;
	}
	if (!bq_muic_set(BQ_COM_USB)) {
		for (i = 0; i < 6; i++) {
			usleep(40000);
			if (!bq_muic_ctrl1(&v))
				break;
		}
		if (v == BQ_COM_USB) {
			g_muic_ok = 2;
			g_muic_after = v;
			klog("BQ_INIT muic ok=2 before=%02x after=%02x\n", g_muic_before, v);
			return;
		}
	}
	/* 再补一次沿：OPEN -> 100ms -> USB */
	bq_muic_set(BQ_COM_OPEN);
	usleep(100000);
	bq_muic_set(BQ_COM_USB);
	usleep(80000);
	v = 0xff;
	bq_muic_ctrl1(&v);
	g_muic_after = v;
	g_muic_ok = (v == BQ_COM_USB) ? 3 : 0;
	plog("muic ok=%d ctrl1 %02x->%02x\n", g_muic_ok, g_muic_before, g_muic_after);
	klog("BQ_INIT muic ok=%d before=%02x after=%02x\n", g_muic_ok, g_muic_before, g_muic_after);
}

static void cmd_muicsw(char *a)
{
	unsigned char v = 0xff;

	while (a && *a == ' ')
		a++;
	if (!a || !*a) {
		if (!bq_muic_ctrl1(&v))
			con_printf("muic ctrl1=%02x ok=%d\r\n", v, g_muic_ok);
		else
			con_puts("muic ctrl1 read fail\r\n");
		return;
	}
	if (!strncmp(a, "usb", 3)) {
		bq_muic_set(BQ_COM_USB);
	} else if (!strncmp(a, "open", 4)) {
		bq_muic_set(BQ_COM_OPEN);
	} else if (!strncmp(a, "uart", 4)) {
		bq_muic_set(BQ_COM_UART);
	} else if (!strncmp(a, "edge", 4)) {
		bq_muic_set(BQ_COM_OPEN);
		usleep(100000);
		bq_muic_set(BQ_COM_USB);
	} else {
		con_puts("? muicsw usb|open|uart|edge\r\n");
		return;
	}
	usleep(60000);
	v = 0xff;
	if (!bq_muic_ctrl1(&v))
		con_printf("muicsw %s -> ctrl1=%02x\r\n", a, v);
	else
		con_printf("muicsw %s -> read fail\r\n", a);
}

/* ---------------- v272: 电池 / 充电状态（只读） ----------------
 * max77705 的三个客户端各管一段：
 *   0x69 充电器  INT_OK=0xB2  DETAILS_00=0xB3  DETAILS_01=0xB4  CNFG_00=0xB7
 *   0x36 电量计  STATUS=0x00  SOC=0x06  TEMP=0x08  VCELL=0x09  CURRENT=0x0A
 * 电量计是 max17042 血统：16 位大端，VCELL LSB=78.125uV（>>3 后 1.25mV），
 * SOC LSB=1/256%，CURRENT 有符号 156.25uA，TEMP LSB=1/256℃。
 * 全部只读；要改充电模式走 `bat mode <hex>`，不自动改。
 */
#define BQ_CHG_ADDR	0x69
#define BQ_FG_ADDR	0x36
#define BQ_CHG_REG_INT_OK	0xb2
#define BQ_CHG_REG_DTLS00	0xb3
#define BQ_CHG_REG_DTLS01	0xb4
#define BQ_CHG_REG_CNFG00	0xb7

static int bq_fg16(int addr, int reg, int *v)
{
	unsigned char b[2];
	int r = bq_i2c_rd_raw(BQ_MUIC_BUS, addr, reg, b, 2);

	if (r)
		return r;
	/* max77705 电量计是**小端**：驱动里 w = data[1]<<8 | data[0]，
	 * 也就是先收到的字节是低字节。v272 按大端读过一次，读出 127%、8V。 */
	*v = (b[1] << 8) | b[0];
	return 0;
}

/* v274: /proc/fb 有内容 = 已经有 framebuffer 驱动（simplefb）绑上去、
 * fbcon 会接管 VT。此后屏幕归 tty1，我们的裸写诊断行必须让位，
 * 否则会和 VT 内容互相覆盖、字全花。 */
static void bq_fbcon_probe(void)
{
	char b[128];
	int fd = open("/proc/fb", O_RDONLY);
	int n;

	if (fd < 0)
		return;
	n = read(fd, b, sizeof(b) - 1);
	close(fd);
	if (n <= 0)
		return;
	b[n] = 0;
	if (strstr(b, "fb"))
		g_fbcon = 1;
}

/* v275: 打印内核原始日志。printk 现在多半落在非活动的 VT0 上，屏上
 * 看不到；/dev/kmsg 是唯一能读到真话的地方（O_NONBLOCK 才不会挂死）。
 * 用法：dmesg [关键字]  —— 最多打 40 行，避免把串口刷爆。 */
static void cmd_dmesg(char *a)
{
	char *pat = a;
	static char buf[8192];
	int fd, n, shown = 0;

	while (pat && *pat == ' ')
		pat++;
	if (pat && !*pat)
		pat = NULL;

	fd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK);
	if (fd < 0) {
		con_puts("dmesg: no /dev/kmsg\r\n");
		return;
	}
	while ((n = read(fd, buf, sizeof(buf) - 1)) > 0 && shown < 400) {
		char *q = buf, *end = buf + n;

		while (q < end && shown < 400) {
			char *nl = memchr(q, '\n', end - q);
			int len = nl ? (int)(nl - q) : (int)(end - q);
			char *semi = memchr(q, ';', len);

			/* fix3z28: 只跳屏镜像（facility=2） */
			if (semi && (atoi(q) >> 3) == 2) {
				q += len + (nl ? 1 : 0);
				continue;
			}
			if (semi) {
				char *t = semi + 1;
				int tl = len - (int)(t - q);
				char line[200];
				char ts[16] = "";
				char *c1, *c2, *c3;

				/* fix3z12: 记录格式 prio,seq,usec,flags;msg，
				 * 把 usec 带出来，才能和 /proc/bqtick 对表。 */
				c1 = memchr(q, ',', len);
				c2 = c1 ? memchr(c1 + 1, ',', len - (int)(c1 - q) - 1) : NULL;
				c3 = c2 ? memchr(c2 + 1, ',', len - (int)(c2 - q) - 1) : NULL;
				if (c3 && c3 > c2 + 1 &&
				    (int)(c3 - c2 - 1) < (int)sizeof(ts)) {
					memcpy(ts, c2 + 1, (size_t)(c3 - c2 - 1));
					ts[c3 - c2 - 1] = 0;
				}
				if (tl > 0 && tl < (int)sizeof(line)) {
					memcpy(line, t, tl);
					line[tl] = 0;
					if (!pat || strstr(line, pat)) {
						con_printf("[%s] %s\r\n", ts, line);
						shown++;
					}
				}
			}
			q += len + (nl ? 1 : 0);
		}
	}
	close(fd);
	if (!shown)
		con_puts("dmesg: (no match)\r\n");
}



/* v285: 把 VT1 的文本内容读出来（/dev/vcs1，每个字符一格、无换行、
 * 满 180 列一行）。屏幕上"到底写了什么"不用猜，直接看这里。 */
static void cmd_vt(char *a)
{
	/* fix3x: 列数不能再写死 180。fbcon 装上 TER16x32 之后 VT 是 90x95，
	 * 按 180 列解会把两行粘成一行、看起来像乱码。/dev/vcsa1 的头四个
	 * 字节就是 rows/cols/x/y，直接问它，别猜。 */
	static char buf[192 * 200];
	static char line[256];
	unsigned char vcsa[4];
	int fd, n, i, r, shown = 0;
	int cols = 180, rows = 32;

	fd = open("/dev/vcsa1", O_RDONLY);
	if (fd >= 0) {
		if (read(fd, vcsa, sizeof(vcsa)) == sizeof(vcsa) && vcsa[0] && vcsa[1]) {
			rows = vcsa[0];
			cols = vcsa[1];
		}
		close(fd);
	}
	if (cols < 20 || cols > 255 || rows < 1 || rows > 255)
		cols = 180, rows = 32;

	fd = open("/dev/vcs1", O_RDONLY);
	if (fd < 0) {
		con_puts("vt: no /dev/vcs1\r\n");
		return;
	}
	n = read(fd, buf, sizeof(buf));
	close(fd);
	if (n <= 0) {
		con_puts("vt: empty\r\n");
		return;
	}
	con_printf("vt: %dx%d (vcsa)\r\n", cols, rows);
	for (r = 0; r < n / cols && r < rows && shown < 40; r++) {
		int len = cols < (int)sizeof(line) - 1 ? cols : (int)sizeof(line) - 1;

		memcpy(line, buf + r * cols, len);
		line[len] = 0;
		for (i = len - 1; i >= 0 && (line[i] == ' ' || !line[i]); i--)
			line[i] = 0;
		if (!line[0])
			continue;
		con_printf("vt%02d|%s\r\n", r, line);
		shown++;
	}
	if (!shown)
		con_puts("vt: (all blank)\r\n");
}

static void cmd_blank(char *a)
{
	int fd;
	char c;

	while (a && *a == ' ')
		a++;
	c = (a && *a == '1') ? '1' : '0';
	fd = open("/sys/class/graphics/fb0/blank", O_WRONLY);
	if (fd < 0) {
		con_puts("blank: no /dev/fb0\r\n");
		return;
	}
	write(fd, &c, 1);
	close(fd);
	con_printf("blank=%c\r\n", c);
}

/* ---------------- fix3x: 帧缓冲扫描基址判定 ----------------
 * 面板是 S6E3HA9 命令模式：dtbo_x/0.dts:7492 的
 * qcom,mdss-dsi-panel-type = "dsi_cmd_mode"，DDIC 自带 GRAM。命令模式下
 * "谁写了哪块内存"和"屏上显示什么"是两件可以脱钩的事，所以先做一个只写
 * 内存、不碰 DSI/DPU/背光/时钟的实验，把两个变量分开：
 *
 *   fill ff0000            写 0x9c400000（simpledrm 认领的那块）
 *   fill 00ff00 9d000000   写 bq_dtb.c 画色带的地址（+12 MiB）
 *
 * 回读值一起打出来：回读不对 = 没写进去（映射/写穿问题）；
 * 回读对而屏不变 = 写进去了但没人扫（扫描侧问题）。
 */
#define BQ_FB_DEFAULT_PA	0x9c400000UL	/* simpledrm memory-region 基址 */
#define BQ_FILL_W		1440UL
#define BQ_FILL_H		3040UL

static void cmd_fill(char *a)
{
	unsigned long color, addr = BQ_FB_DEFAULT_PA;
	unsigned long n = BQ_FILL_W * BQ_FILL_H;
	unsigned long i, base, off, sz;
	char *end;
	u32 *fb;
	void *p0;
	int fd;

	while (a && *a == ' ')
		a++;
	if (!a || !*a) {
		con_puts("usage: fill <hexcolor> [addr]\r\n");
		return;
	}
	color = strtoul(a, &end, 16) & 0xffffffUL;
	while (*end == ' ')
		end++;
	if (*end)
		addr = strtoul(end, NULL, 16);

	if (addr < 0x40000000UL) {
		con_printf("BQ_INIT fill addr=%lx color=%lx ok=%d\r\n",
			   addr, color, -2);
		con_puts("fill: addr below 0x40000000 refused\r\n");
		return;
	}

	base = addr & ~0xfffUL;
	off = addr - base;
	sz = (off + n * sizeof(u32) + 0xfffUL) & ~0xfffUL;

	fd = open("/dev/mem", O_RDWR | O_SYNC);
	if (fd < 0) {
		con_printf("BQ_INIT fill addr=%lx color=%lx ok=%d\r\n",
			   addr, color, -1);
		con_puts("fill: no /dev/mem\r\n");
		return;
	}
	p0 = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)base);
	close(fd);
	if (p0 == MAP_FAILED) {
		con_printf("BQ_INIT fill addr=%lx color=%lx ok=%d\r\n",
			   addr, color, -1);
		con_puts("fill: map fail\r\n");
		return;
	}

	/* 非 RAM 的 pfn 上 arm64 的 phys_mem_access_prot() 给的是 noncached，
	 * 写穿不经过 cache，DPU 那边立刻能看到；这点和 bq_dtb.c:99-104 的
	 * "cacheable 写会留在 cache 里、控制器仍扫旧内容"是同一个道理。 */
	fb = (u32 *)((char *)p0 + off);
	/* 4.4M 个 noncached 32 位写，单核上要一会儿；先喊一声，免得以为挂了 */
	con_printf("fill: writing %lu KiB @ %lx ...\r\n",
		   (n * sizeof(u32)) >> 10, addr);
	for (i = 0; i < n; i++)
		fb[i] = (u32)color;
	msync(p0, sz, MS_SYNC);

	con_printf("BQ_INIT fill addr=%lx color=%lx ok=%d\r\n", addr, color, 0);
	con_printf("fill: %lux%lu=%lu KiB rb0=%08lx rbmid=%08lx\r\n",
		   BQ_FILL_W, BQ_FILL_H, (n * sizeof(u32)) >> 10,
		   (unsigned long)fb[0], (unsigned long)fb[n / 2]);
	munmap(p0, sz);
}

static void cmd_bat(char *a)
{
	unsigned char ok = 0, d0 = 0, d1 = 0, cfg = 0;
	int vcell = 0, soc = 0, cur = 0, temp = 0, status = 0;
	int chgin, chg, batp, v_mv, soc_pct, i_ma, t_c;

	while (a && *a == ' ')
		a++;

	if (!strncmp(a, "mode ", 5)) {
		int val = (int)strtoul(a + 5, NULL, 16);

		if (bq_i2c_wr(BQ_MUIC_BUS, BQ_CHG_ADDR, BQ_CHG_REG_CNFG00, val))
			con_puts("bat mode: write fail\r\n");
		else
			con_printf("bat mode -> %02x\r\n",
				   bq_i2c_rd(BQ_MUIC_BUS, BQ_CHG_ADDR,
					     BQ_CHG_REG_CNFG00, &cfg) ? 0xff : cfg);
		return;
	}

	if (bq_i2c_rd_raw(BQ_MUIC_BUS, BQ_CHG_ADDR, BQ_CHG_REG_INT_OK, &ok, 1) ||
	    bq_i2c_rd_raw(BQ_MUIC_BUS, BQ_CHG_ADDR, BQ_CHG_REG_DTLS00, &d0, 1) ||
	    bq_i2c_rd_raw(BQ_MUIC_BUS, BQ_CHG_ADDR, BQ_CHG_REG_DTLS01, &d1, 1) ||
	    bq_i2c_rd_raw(BQ_MUIC_BUS, BQ_CHG_ADDR, BQ_CHG_REG_CNFG00, &cfg, 1)) {
		con_puts("bat: charger read fail (0x69)\r\n");
		return;
	}
	if (bq_fg16(BQ_FG_ADDR, 0x00, &status) ||
	    bq_fg16(BQ_FG_ADDR, 0x06, &soc) ||
	    bq_fg16(BQ_FG_ADDR, 0x09, &vcell) ||
	    bq_fg16(BQ_FG_ADDR, 0x0a, &cur) ||
	    bq_fg16(BQ_FG_ADDR, 0x08, &temp)) {
		con_puts("bat: fuelgauge read fail (0x36)\r\n");
		return;
	}

	chgin = !!(ok & 0x40);		/* CHGIN_OK */
	chg = !!(ok & 0x10);		/* CHG_OK */
	batp = !!(ok & 0x08);		/* BAT_OK */
	{
		/* VCELL：14 位，LSB 78.125uV，高位在 [15:12]，低位在 [11:0] */
		u32 t1 = (u32)(vcell & 0x0fff) * 78125u / 1000000u;
		u32 t2 = (u32)((vcell & 0xf000) >> 4) * 78125u / 1000000u;

		v_mv = (int)(t1 + (t2 << 4));
	}
	soc_pct = soc >> 8;			/* 高字节就是整数 % */
	i_ma = (short)cur * 5 / 32;		/* 156.25uA/LSB = 5/32 mA */
	t_c = (signed char)(temp >> 8);		/* 整数部分在小端高字节，带符号 */

	con_printf("bat: chgin=%d chg=%d bat=%d mode=%02x dtls=%02x/%02x "
		   "soc=%d%% v=%dmV i=%dmA t=%dC fgst=%04x\r\n",
		   chgin, chg, batp, cfg, d0, d1, soc_pct, v_mv, i_ma, t_c,
		   status);
}

/* ── v286: 电池守门员（M1.2） ─────────────────────────────────────
 * 目标：长期插着充电器供电，电量锁在 80% 以下，温度不越线。
 *
 * max77705 的 CNFG_00.MODE[3:0] 决定电源路径：
 *   0x04 = BUCK_ON          只用 VBUS 供系统，不给电池充（想省电/限充就用它）
 *   0x05 = BUCK_CHG_ON      正常充电（原厂常用值）
 *   0x0f = BUCK_CHG_BOOST_OTG 全开，原厂默认
 *
 * 策略带滞回，避免在阈值上反复横跳：
 *   soc >= 80% 或 temp >= 40℃      -> 0x04 停充
 *   soc <= 75% 且 temp <  38℃      -> 0x05 恢复充电
 * 中间区间保持现状不动。
 */
#define BQ_SOC_HIGH	80
#define BQ_SOC_LOW	75
#define BQ_T_HIGH	40
#define BQ_T_LOW	38

static int g_gov_hi = BQ_SOC_HIGH;	/* 可被 /tmp/govlim 覆盖，便于现场验证 */
static int g_gov_lo = BQ_SOC_LOW;
static int g_gov_soc = -1;
static int g_gov_t = -127;
static int g_gov_mode = -1;	/* 上一次看到的 MODE */
static int g_gov_acts;		/* 累计动作次数 */

/* 往内核日志里留一行（不刷屏，dmesg 能查到）；console_loglevel=7 时
 * KERN_DEBUG 不上屏，避免 BQCON/BQ_INIT 诊断行盖住标准 DRM 启动控制台。 */
static void klog(const char *fmt, ...)
{
	char b[200];
	va_list ap;
	int n, fd;

	va_start(ap, fmt);
	n = snprintf(b, sizeof(b), "<7>");
	n += vsnprintf(b + n, sizeof(b) - n, fmt, ap);
	va_end(ap);
	if (n <= 3)
		return;
	fd = open("/dev/kmsg", O_WRONLY);
	if (fd < 0)
		return;
	write(fd, b, n);
	close(fd);
}

static void bq_batt_gov(void)
{
	int soc = 0, temp = 0, mode = -1;
	unsigned char cfg = 0;

	if (bq_fg16(BQ_FG_ADDR, 0x06, &soc) ||
	    bq_fg16(BQ_FG_ADDR, 0x08, &temp))
		return;
	g_gov_soc = soc >> 8;
	g_gov_t = (signed char)(temp >> 8);

	/* 现场可调的阈值：/tmp/govlim 一行 "hi lo"（默认 80/75）。
	 * 有了它，"限充"这条链不用改内核就能验证：把 hi/lo 调成当前电量
	 * 附近，10 秒内就能看到 MODE 在 0x04/0x05 之间翻。 */
	{
		char lb[32];
		int hi, lo;

		if (rd_file("/tmp/govlim", lb, sizeof(lb)) > 0 &&
		    sscanf(lb, "%d %d", &hi, &lo) == 2 &&
		    hi > lo && lo >= 20 && hi <= 100) {
			g_gov_hi = hi;
			g_gov_lo = lo;
		}
	}

	if (bq_i2c_rd_raw(BQ_MUIC_BUS, BQ_CHG_ADDR, BQ_CHG_REG_CNFG00,
			  &cfg, 1))
		return;
	cfg &= 0x0f;
	g_gov_mode = cfg;

	if (g_gov_soc >= g_gov_hi || g_gov_t >= BQ_T_HIGH)
		mode = 0x04;
	else if (g_gov_soc <= g_gov_lo && g_gov_t < BQ_T_LOW)
		mode = 0x05;

	if (mode >= 0 && mode != cfg) {
		if (bq_i2c_wr(BQ_MUIC_BUS, BQ_CHG_ADDR, BQ_CHG_REG_CNFG00,
			      mode)) {
			klog("batgov: write mode %02x failed\n", mode);
		} else {
			g_gov_mode = mode;
			g_gov_acts++;
			klog("batgov: soc=%d%% t=%dC mode %02x->%02x\n",
			     g_gov_soc, g_gov_t, cfg, mode);
		}
	}
	{
		/* 守门员跑在 PID1 里，控制台是另一进程，看不到这些变量；
		 * 状态落一行到 /tmp/gov，gov 命令再读回来。 */
		char st[96];

		snprintf(st, sizeof(st),
			 "soc=%d t=%d mode=%02x acts=%d lim=%d/%d\n",
			 g_gov_soc, g_gov_t, g_gov_mode, g_gov_acts,
			 g_gov_hi, g_gov_lo);
		wr("/tmp/gov", st);
	}
}

static void cmd_gov(char *a)
{
	char st[128] = "?";
	int soc = 0, temp = 0, hi = g_gov_hi, lo = g_gov_lo;
	unsigned char cfg = 0;

	while (a && *a == ' ')
		a++;
	/* gov set <hi> <lo>：给现场验证用，写 /tmp/govlim，
	 * 守门员下一轮（≤10 秒）就会按新阈值动作。 */
	if (a && !strncmp(a, "set ", 4)) {
		char lb[32];

		if (sscanf(a + 4, "%d %d", &hi, &lo) == 2 &&
		    hi > lo && lo >= 20 && hi <= 100) {
			snprintf(lb, sizeof(lb), "%d %d\n", hi, lo);
			wr("/tmp/govlim", lb);
			con_printf("gov: limits -> off@%d%% on@%d%%\r\n",
				   hi, lo);
		} else {
			con_puts("gov: usage gov set <hi> <lo> (20..100, hi>lo)\r\n");
		}
		return;
	}

	if (bq_fg16(BQ_FG_ADDR, 0x06, &soc) == 0 &&
	    bq_fg16(BQ_FG_ADDR, 0x08, &temp) == 0)
		soc = soc >> 8, temp = (signed char)(temp >> 8);
	if (bq_i2c_rd_raw(BQ_MUIC_BUS, BQ_CHG_ADDR, BQ_CHG_REG_CNFG00, &cfg, 1))
		cfg = 0xff;
	if (rd_file("/tmp/gov", st, sizeof(st)) < 0) {
		/* v299: 状态文件末尾没有换行，直接拼在 prompt 后面会变成
		 * "no-statusbq>"。这里统一保证以换行结尾。 */
		strcpy(st, "no-status\n");
	} else {
		size_t l = strlen(st);

		if (l == 0 || st[l - 1] != '\n') {
			if (l < sizeof(st) - 2) {
				st[l] = '\n';
				st[l + 1] = 0;
			}
		}
	}
	/* v299: limit 从 /tmp/govlim 读，之前只显示进程内默认值，
	 * 现场用 gov set 改过阈值后显示会对不上。 */
	{
		char lb[32];

		if (rd_file("/tmp/govlim", lb, sizeof(lb)) > 0) {
			int h2, l2;

			if (sscanf(lb, "%d %d", &h2, &l2) == 2 && h2 > l2) {
				hi = h2;
				lo = l2;
			}
		}
	}

	con_printf("gov: live soc=%d%% t=%dC mode=%02x | limit %d/%d "
		   "(off@%d%% on@%d%%) | last %s",
		   soc, temp, cfg & 0x0f, hi, lo, hi, lo, st);
}

/* v247: 控制台是独立子进程，由 PID1 看着。它死了就再起一个 ——
 * 上一版就是"控制台悄无声息地没了"，而外面看不出任何区别。 */
/* v303: 起 Debian。
 * 不格式化任何分区——只把 squashfs 放在 /data（sda31, ext4, 107GB 空闲）
 * 里，loop 挂成只读下盘，overlay 的 upper/work 放在 /data/ovl（持久化）。
 * 然后 switch_root：把 /dev /proc /sys 移进新根，chroot 后 exec /sbin/init。
 * 失败就原样退回 initramfs 控制台（不破坏任何东西）。 */
static int bq_setup_loop(const char *file, char *dev, size_t n)
{
	int cfd, lfd, ffd, num;

	cfd = open("/dev/loop-control", O_RDWR);
	if (cfd < 0)
		return -1;
	num = ioctl(cfd, LOOP_CTL_GET_FREE);
	close(cfd);
	if (num < 0)
		return -1;
	snprintf(dev, n, "/dev/loop%d", num);
	mknod(dev, S_IFBLK | 0600, makedev(7, num));	/* 兜底 */
	ffd = open(file, O_RDONLY);
	if (ffd < 0)
		return -1;
	lfd = open(dev, O_RDWR);
	if (lfd < 0) {
		close(ffd);
		return -1;
	}
	if (ioctl(lfd, LOOP_SET_FD, ffd) < 0) {
		close(lfd);
		close(ffd);
		return -1;
	}
	close(lfd);
	close(ffd);
	return 0;
}

static void bq_dump_state(void)
{
	int in, out, n, total = 0;
	char b[1024];

	out = open("/data/bq-dmesg.txt", O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (out < 0) {
		plog("dump open fail errno=%d\n", errno);
		klog("BQ_INIT dump open fail errno=%d\n", errno);
		return;
	}
	n = snprintf(b, sizeof(b),
		     "== bq-init ==\ni2c_mux=%d/2 muic ok=%d ctrl1 %02x->%02x udc=%s\n",
		     g_i2c_mux_ok, g_muic_ok, g_muic_before, g_muic_after, g_udc);
	if (n > 0)
		write(out, b, n);
	in = open("/dev/kmsg", O_RDONLY | O_NONBLOCK);
	if (in < 0) {
		fsync(out);
		close(out);
		return;
	}
	while (total < 500000) {
		n = read(in, b, sizeof(b));
		if (n <= 0)
			break;
		if (write(out, b, n) != n)
			break;
		total += n;
	}
	close(in);
	fsync(out);
	close(out);
	/* fix3g: ext4 上"新建文件的目录项"不随 fsync(file) 落盘，
	 * 而 Android 给 /data 挂的是 noauto_da_alloc（关掉了 auto_da_alloc
	 * 那条兜底）。fix3f 的 dump 明明写了 7537 字节、回安卓却查无此文件，
	 * 就是这个原因。这里连目录一起 fsync。 */
	{
		int dfd = open("/data", O_RDONLY | O_DIRECTORY);

		if (dfd >= 0) {
			fsync(dfd);
			close(dfd);
		}
	}
	klog("BQ_INIT dump done bytes=%d\n", total);
	plog("dump done bytes=%d\n", total);
}

static void plog(const char *fmt, ...)
{
	char b[256];
	char t[32];
	va_list ap;
	int n, fd, m;

	{
		int f = open("/proc/uptime", O_RDONLY);
		int r = f >= 0 ? read(f, t, sizeof(t) - 1) : -1;

		if (r > 0)
			t[r] = 0;
		else
			strcpy(t, "?");
		if (f >= 0)
			close(f);
	}
	m = snprintf(b, sizeof(b), "BQ %s ", t);
	va_start(ap, fmt);
	n = vsnprintf(b + m, sizeof(b) - m, fmt, ap);
	va_end(ap);
	if (n <= 0)
		return;
	n += m;
	fd = open("/dev/pmsg0", O_WRONLY);
	if (fd < 0)
		return;
	write(fd, b, n);
	close(fd);
}

/* Copy a small file from initramfs/sysfs into persistent /data. */
static int bq_copy_file(const char *src, const char *dst)
{
	int in, out, rc = 0;
	char buf[8192];
	ssize_t n;

	in = open(src, O_RDONLY);
	if (in < 0)
		return -1;
	out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (out < 0) {
		close(in);
		return -1;
	}
	while ((n = read(in, buf, sizeof(buf))) > 0) {
		ssize_t off = 0;

		while (off < n) {
			ssize_t w = write(out, buf + off, n - off);

			if (w <= 0) {
				rc = -1;
				break;
			}
			off += w;
		}
		if (rc)
			break;
	}
	if (n < 0)
		rc = -1;
	if (rc == 0)
		fsync(out);
	close(in);
	close(out);
	return rc;
}

/* Recursively remove one entry on the old initramfs rootfs. */
static void bq_rm_rf_path(const char *path)
{
	DIR *d = opendir(path);
	struct dirent *de;

	if (!d) {
		unlink(path);
		return;
	}
	while ((de = readdir(d))) {
		char child[512];
		struct stat st;
		int n;

		if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
			continue;
		n = snprintf(child, sizeof(child), "%s/%s", path, de->d_name);
		if (n < 0 || n >= (int)sizeof(child))
			continue;
		if (lstat(child, &st))
			continue;
		if (S_ISDIR(st.st_mode)) {
			bq_rm_rf_path(child);
			rmdir(child);
		} else {
			unlink(child);
		}
	}
	closedir(d);
}

/*
 * switch_root semantics: after /dev /proc /sys /run /tmp /data have been
 * MS_MOVE'd into /newroot, remove everything else from the old initramfs
 * rootfs (ramfs pages are freed by unlink), keeping the newroot mount point.
 */
static void bq_clear_old_root(void)
{
	DIR *d = opendir("/");
	struct dirent *de;

	if (!d)
		return;
	while ((de = readdir(d))) {
		char path[512];
		struct stat st;
		int n;

		if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..") ||
		    !strcmp(de->d_name, "newroot"))
			continue;
		n = snprintf(path, sizeof(path), "/%s", de->d_name);
		if (n < 0 || n >= (int)sizeof(path))
			continue;
		if (lstat(path, &st))
			continue;
		if (S_ISDIR(st.st_mode)) {
			bq_rm_rf_path(path);
			rmdir(path);
		} else {
			unlink(path);
		}
	}
	closedir(d);
}

/* 90s boot handshake watchdog, forked in the new root before exec. */
static void bq_arm_watchdog(void)
{
	pid_t wd = fork();

	if (wd != 0)
		return;
	sleep(90);
	if (access("/data/boot-ok", F_OK)) {
		int fd = open("/dev/kmsg", O_WRONLY);

		if (fd >= 0) {
			static const char msg[] =
				"<2>boot: no boot-ok after 90s, rebooting\n";

			if (write(fd, msg, sizeof(msg) - 1) < 0)
				;
			close(fd);
		}
		/*
		 * Emergency reboot must not depend on the root filesystem.
		 * sync() blocks forever when the UFS controller is wedged,
		 * which is exactly when this watchdog is needed; ext4
		 * journals recover /data and the overlay after the reboot.
		 */
		reboot(RB_AUTOBOOT);
	}
	_exit(0);
}

/* Periodic dmesg snapshot used as the systemd boot-attempt forensic log. */
static void bq_spawn_dmesg_logger(void)
{
	pid_t p = fork();

	if (p != 0)
		return;
	{
		int fd = open("/dev/null", O_RDWR);

		if (fd >= 0) {
			dup2(fd, 0);
			dup2(fd, 1);
			dup2(fd, 2);
			if (fd > 2)
				close(fd);
		}
	}
	execl("/bin/sh", "sh", "-c",
	      "sleep 8; dmesg > /data/systemd-attempt-dmesg.log 2>/dev/null; "
	      "sleep 12; dmesg > /data/systemd-attempt-dmesg.log 2>/dev/null; "
	      "sleep 20; dmesg > /data/systemd-attempt-dmesg.log 2>/dev/null; "
	      "sleep 30; dmesg > /data/systemd-attempt-dmesg.log 2>/dev/null",
	      (char *)NULL);
	_exit(127);
}

/* Sprint 5.0: rootfs selection. Prefer the Ubuntu squashfs when present and
 * not disabled by /data/no-ubuntu or a previous failed Ubuntu boot
 * (/data/ubuntu-fallback); keep the Debian squashfs/overlay as a rollback
 * path (the old boot.img also selects Debian unconditionally). */
struct bq_rootfs {
	const char *image;
	const char *ovl;
};

static int bq_select_rootfs(struct bq_rootfs *sel)
{
	if (access("/data/no-ubuntu", F_OK) != 0 &&
	    access("/data/ubuntu-fallback", F_OK) != 0 &&
	    access("/data/ubuntu.squashfs", R_OK) == 0) {
		sel->image = "/data/ubuntu.squashfs";
		sel->ovl = "/data/ovl-ubuntu";
		return 0;
	}
	if (access("/data/debian.squashfs", R_OK) == 0) {
		sel->image = "/data/debian.squashfs";
		sel->ovl = "/data/ovl";
		return 0;
	}
	return -1;
}

static void cmd_boot(const char *a)
{
	char loopdev[32], opt[512], ovl_upper[160], ovl_work[160];
	struct bq_rootfs sel;
	int r;

	(void)a;
	mkdir("/data", 0755);
	/* main() already mounted /data before boot accounting; mount only if
	 * it is not reachable yet, so /data stays a single mount instance. */
	errno = 0;
	if (access("/data/ubuntu.squashfs", R_OK) == 0 ||
	    access("/data/debian.squashfs", R_OK) == 0)
		r = 0;
	else
		r = bq_data_mount() == 0 ? 0 : -1;
	klog("BQ_INIT cmd_boot mount r=%d errno=%d\n", r, errno);
	plog("cmd_boot mount r=%d errno=%d\n", r, errno);
	if (r && errno != EBUSY) {
		con_printf("boot: mount /data errno=%d\r\n", errno);
		return;
	}
	bq_dump_state();		/* fix3c: 把整条内核日志落进 /data，回安卓直接 adb pull */
	if (bq_select_rootfs(&sel)) {
		plog("cmd_boot: squashfs missing\n");
		con_puts("boot: no rootfs squashfs (/data/ubuntu.squashfs or /data/debian.squashfs)\r\n");
		return;
	}
	klog("BQ_INIT cmd_boot rootfs=%s ovl=%s\n", sel.image, sel.ovl);
	plog("cmd_boot rootfs=%s ovl=%s\n", sel.image, sel.ovl);
	if (strcmp(sel.image, "/data/ubuntu.squashfs") == 0) {
		/* Cleared by bq-ready.service on a successful Ubuntu boot.  If this
		 * attempt never reaches bq-ready, early accounting on the next boot
		 * turns it into /data/ubuntu-fallback and boots Debian instead. */
		int ua = open("/data/ubuntu-attempt",
			      O_WRONLY | O_CREAT | O_TRUNC, 0644);

		if (ua >= 0)
			close(ua);
	}
	/* fix3z29: 上一轮留下的 boot-ok 会让 90s 哨兵误以为这轮已就绪；
	 * 切根前先删掉，要求本次 bq-init 重新写一份。
	 * Sprint 4.0: 同时落一份 boot-attempt，下次 initramfs 启动据此对账：
	 * 有 attempt 无 boot-ok 即上一轮（包括 panic/自动重启）未成功。 */
	unlink("/data/boot-ok");
	{
		int fa = open("/data/boot-attempt",
			      O_WRONLY | O_CREAT | O_TRUNC, 0644);

		if (fa >= 0) {
			if (write(fa, "1\n", 2) < 0)
				;
			close(fa);
		}
	}
	if (bq_setup_loop(sel.image, loopdev, sizeof(loopdev))) {
		plog("cmd_boot: loop errno=%d\n", errno);
		con_printf("boot: loop setup errno=%d\r\n", errno);
		return;
	}
	mkdir("/lower", 0755);
	errno = 0;
	if (mount(loopdev, "/lower", "squashfs", MS_RDONLY, NULL)) {
		plog("cmd_boot: squashfs mount errno=%d\n", errno);
		con_printf("boot: squashfs mount errno=%d\r\n", errno);
		return;
	}
	snprintf(ovl_upper, sizeof(ovl_upper), "%s/upper", sel.ovl);
	snprintf(ovl_work, sizeof(ovl_work), "%s/work", sel.ovl);
	mkdir(sel.ovl, 0755);
	mkdir(ovl_upper, 0755);
	mkdir(ovl_work, 0755);
	mkdir("/newroot", 0755);
	snprintf(opt, sizeof(opt),
		 "lowerdir=/lower,upperdir=%s,workdir=%s", ovl_upper, ovl_work);
	errno = 0;
	if (mount("overlay", "/newroot", "overlay", 0, opt)) {
		con_printf("boot: overlay errno=%d\r\n", errno);
		return;
	}
	{
		/* /sbin/init 是指向 /lib/systemd/systemd 的绝对符号链接，
		 * access() 会在【当前根】里解析它，initramfs 里当然没有；
		 * 所以这里用 lstat 只验证链接本身在不在。 */
		struct stat sb;

		if (lstat("/newroot/sbin/init", &sb) ||
		    lstat("/newroot/lib/systemd/systemd", &sb)) {
			con_puts("boot: /newroot/sbin/init missing\r\n");
			return;
		}
	}

	/* Preserve previous-boot pstore evidence before /sys moves into newroot. */
	bq_copy_file("/sys/fs/pstore/console-ramoops-0",
		     "/data/pstore-prev-console.log");
	bq_copy_file("/sys/fs/pstore/dmesg-ramoops-0",
		     "/data/pstore-prev-dmesg.log");
	bq_copy_file("/sys/fs/pstore/pmsg-ramoops-0",
		     "/data/pstore-prev-pmsg.log");

	con_printf("boot: switch_root -> %s...\r\n", sel.image);

	/*
	 * Standard switch_root layout: this PID 1 owns every initramfs mount;
	 * move them once into /newroot, clear the old rootfs, chroot, then
	 * fork the watchdog in the new root and exec the real init.
	 */
	mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL);
	mkdir("/newroot/dev", 0755);
	mkdir("/newroot/proc", 0755);
	mkdir("/newroot/sys", 0755);
	mkdir("/newroot/run", 0755);
	mkdir("/newroot/tmp", 01777);
	mkdir("/newroot/data", 0755);

	{
		int kfd = open("/dev/kmsg", O_WRONLY);
		struct {
			const char *src;
			const char *dst;
		} moves[] = {
			{ "/dev",  "/newroot/dev"  },
			{ "/proc", "/newroot/proc" },
			{ "/sys",  "/newroot/sys"  },
			{ "/run",  "/newroot/run"  },
			{ "/tmp",  "/newroot/tmp"  },
			{ "/data", "/newroot/data" },
		};
		unsigned int i;
		int move_failed = 0;

		for (i = 0; i < sizeof(moves) / sizeof(moves[0]); i++) {
			if (mount(moves[i].src, moves[i].dst, NULL, MS_MOVE,
				  NULL)) {
				move_failed = 1;
				if (kfd >= 0)
					dprintf(kfd,
						"<2>boot: MS_MOVE %s -> %s errno=%d\n",
						moves[i].src, moves[i].dst,
						errno);
			}
		}
		if (move_failed) {
			if (kfd >= 0) {
				dprintf(kfd, "<2>boot: mount move failed, staying in initramfs\n");
				close(kfd);
			}
			return;
		}

		/* overlay keeps its own reference to the lower squashfs mount */
		umount2("/lower", MNT_DETACH);

		/* console helpers hold the old root; stop them before cleanup */
		if (g_con_pid > 0)
			kill(g_con_pid, SIGKILL);
		if (g_con2_pid > 0)
			kill(g_con2_pid, SIGKILL);

		bq_clear_old_root();

		/*
		 * Standard switch_root: make the new root the mount namespace's
		 * topmost root first.  Just chroot()ing into /newroot leaves the
		 * old initramfs root as mnt_ns->root, so current_chrooted() is
		 * true for PID 1 and all descendants; the kernel then rejects
		 * user namespace creation (unshare -U EPERM), breaking the
		 * sandboxes used by WebKit, Firefox and upower.  Move the overlay
		 * mount onto "/" before chroot, matching busybox/util-linux
		 * switch_root.
		 */
		if (chdir("/newroot") || mount(".", "/", NULL, MS_MOVE, NULL)) {
			if (kfd >= 0) {
				dprintf(kfd, "<2>boot: switch_root MS_MOVE errno=%d\n",
					errno);
				close(kfd);
			}
			sync();
			reboot(RB_AUTOBOOT);
			for (;;)
				pause();
		}
		if (chroot(".") || chdir("/")) {
			if (kfd >= 0) {
				dprintf(kfd, "<2>boot: switch_root chroot errno=%d\n",
					errno);
				close(kfd);
			}
			sync();
			reboot(RB_AUTOBOOT);
			for (;;)
				pause();
		}
		if (kfd >= 0)
			close(kfd);
	}

	sethostname("beyond1q", 9);
	klog("BQ_INIT switch_root complete: new / overlay, /data moved once, old rootfs cleared\n");

	/* Boot policy formerly split across /usr/sbin/bq-init and systemd. */
	if (access("/data/systemd-try", F_OK) == 0 &&
	    access("/data/systemd-ok", F_OK) != 0) {
		if (rename("/data/systemd-try", "/data/systemd-fallback") == 0)
			klog("bq-init: previous systemd trial failed -> systemd-fallback\n");
	}
	if (access("/data/systemd-fallback", F_OK) == 0 ||
	    access("/data/no-systemd", F_OK) == 0) {
		klog("bq-init: legacy rescue path (systemd-fallback or no-systemd)\n");
		bq_arm_watchdog();
		execl("/usr/sbin/bq-init.legacy", "/usr/sbin/bq-init.legacy",
		      (char *)NULL);
		klog("bq-init: exec legacy failed errno=%d\n", errno);
		_exit(127);
	}

	unlink("/data/systemd-ok");
	{
		int fd = open("/data/systemd-try", O_WRONLY | O_CREAT | O_TRUNC,
			      0644);

		if (fd >= 0)
			close(fd);
	}
	klog("bq-init: starting systemd trial (PID1 handoff)\n");
	bq_spawn_dmesg_logger();
	bq_arm_watchdog();
	execl("/lib/systemd/systemd", "systemd", "--system",
	      "--log-target=kmsg", "--log-level=info", (char *)NULL);
	klog("bq-init: exec systemd failed, fallback to legacy errno=%d\n", errno);
	rename("/data/systemd-try", "/data/systemd-fallback");
	execl("/usr/sbin/bq-init.legacy", "/usr/sbin/bq-init.legacy",
	      (char *)NULL);
	_exit(127);
}

/* v307: 默认进 Debian —— 阶段一的目标是"通电即服务器"，不该每次
 * 都要人坐在串口前敲 boot。留两个永久刹车 + 一个可选延迟：
 *   /data/noauto 存在       -> 永久停在 initramfs（在 Debian 里 touch 即可）
 *   /data/boot-fail >= 2    -> 连续两次没起来，自动停手，避免无限重启
 *   /data/boot-delay 写秒数  -> 才等待该秒数并在控制台接受 "stay"（默认 0 秒，立即启动）
 */
static void bq_autoboot(void)
{
	char b[32];
	struct bq_rootfs sel;
	unsigned long fail = 0;
	unsigned int delay = 0;
	int i;

	mkdir("/data", 0755);
	{
		int mr = -1;

		/* fix3z29: autoboot 由 PID1 在 UFS 异步扫描完成前就调用，
		 * 单次 mount 必然 ENOENT。最多等 15s 到 /sys/block/sda
		 * 出现且 /data 真挂上。 */
		for (i = 0; i < 60; i++) {
			if (access("/sys/block/sda", F_OK) == 0)
				mr = bq_data_mount();
			if (mr == 0)
				break;
			usleep(250000);
		}
		plog("autoboot mount r=%d errno=%d\n", mr, errno);
		if (mr) {
			con_puts("auto: /data not ready, stay\r\n");
			return;
		}
	}
	if (bq_select_rootfs(&sel)) {
		plog("autoboot: no squashfs\n");
		con_puts("auto: no rootfs squashfs, stay in initramfs\r\n");
		return;
	}
	if (access("/data/noauto", F_OK) == 0) {
		con_puts("auto: /data/noauto present, stay in initramfs\r\n");
		return;
	}
	if (rd_file("/data/boot-fail", b, sizeof(b)) > 0)
		fail = strtoul(b, NULL, 10);
	if (fail >= 2) {
		plog("autoboot: fail=%lu stay\n", fail);
		con_printf("auto: %lu failed boots, stay in initramfs\r\n", fail);
		return;
	}
	if (rd_file("/data/boot-delay", b, sizeof(b)) > 0) {
		unsigned long d = strtoul(b, NULL, 10);

		if (d > 60)
			d = 60;
		delay = (unsigned int)d;
	}
	if (delay) {
		con_printf("auto: %s in %us, type 'stay' to cancel\r\n", sel.image, delay);
		for (i = 0; i < (int)(delay * 4); i++) {
			if (access("/tmp/stay", F_OK) == 0) {
				plog("autoboot: stay by key\n");
				con_puts("auto: stay\r\n");
				return;
			}
			usleep(250000);
		}
	}
	plog("autoboot: go cmd_boot\n");
	cmd_boot(NULL);
}
static void con_spawn_dev(const char *dev)
{
	int pid;

	if (g_i2c_mux_ok < 0) {
		bq_mux_usb_i2c();
		bq_muic_boot();		/* v269: 把 D+/D- 真正切给 AP */
	}
	pid = fork();
	if (pid == 0) {
		g_con_dev = dev;	/* v274: 子进程按参数挂到 ttyGS0 / tty1 */
		console_run();
		_exit(0);
	}
	if (pid <= 0)
		return;
	if (!strcmp(dev, "/dev/ttyGS0"))
		g_con_pid = pid;
	else
		g_con2_pid = pid;
}

static void con_spawn(void)
{
	con_spawn_dev("/dev/ttyGS0");
	/* v274：屏幕上也要有一个终端（fbcon 绑 tty1） */
	con_spawn_dev("/dev/tty1");
}

/* v274: 把活动 VT 切到 1。
 * 内核的 console=tty0 是 ABL 塞进来的（我们改不掉），fbcon 一旦绑上，
 * 每条 printk 都会让 VT0 整屏滚动一次（1440x3040x4 ≈ 17MB/行）。
 * 把 VT1 设为活动控制台后，printk 仍写进 VT0 的缓冲，但不在屏上重绘，
 * 代价立刻降下来；我们自己的控制台在 VT1，屏上看到的就是它。
 */
static void bq_vt_switch(int n)
{
	int fd = open("/dev/tty0", O_RDWR);

	if (fd < 0)
		return;
	ioctl(fd, 0x5606 /* VT_ACTIVATE */, n);
	close(fd);
}



/* v169: framebuffer 只映射一次。之前每次重绘都 open("/dev/mem") + mmap
 * 17.5MB + munmap —— 实测第二次调用就再也不返回（屏幕停在第一条状态行），
 * 这本身就会伪装成"卡死"。所有频繁重绘都走这个缓存。
 */
static u32 *g_fb_cache;
static size_t g_fb_cache_sz;



/* beyond1q: 直接读物理地址的 n 个 32 位字（走 /dev/mem，页面内偏移自己加）。
 * 用来绕开驱动、独立验证 cmd-db 共享内存里到底是什么。
 */
static int mem_peek32(unsigned long phys, unsigned int *vals, int n)
{
	int fd = open("/dev/mem", O_RDONLY | O_SYNC);
	unsigned long page = phys & ~0xfffUL;
	unsigned int off = phys & 0xfff;
	void *p;
	int i;

	if (fd < 0)
		return -1;
	p = mmap(NULL, 0x2000, PROT_READ, MAP_SHARED, fd, page);
	close(fd);
	if (p == MAP_FAILED)
		return -2;
	for (i = 0; i < n; i++)
		vals[i] = *(volatile unsigned int *)((char *)p + off + i * 4);
	munmap(p, 0x2000);
	return 0;
}


/* ---------- v110/v111: PHY 寄存器只读 dump（写操作已撤，改由内核驱动做） ---------- */
#define BQ_PHY   0x88e2000UL

static void hsphy_retry(char *l1, int n1, char *l2, int n2)
{
	static const unsigned int off[6] = { 0x0, 0x94, 0x50, 0x64, 0x3c, 0xa0 };
	unsigned int v[6];
	int i;

	for (i = 0; i < 6; i++) {
		if (mem_peek32(BQ_PHY + off[i], &v[i], 1))
			v[i] = 0xdeadbeef;
	}
	snprintf(l1, n1, "phy0 %08x %08x %08x %08x %08x %08x",
		 v[0], v[1], v[2], v[3], v[4], v[5]);
	snprintf(l2, n2, "phy1 rev/94/50/64/3c/a0 (kernel inits phy)");
}

/* 在 dmesg 里找含 key 的第一行，拷进 out（截断） */
static int find_line(const char *buf, const char *key, char *out, int outsz)
{
	const char *p = strstr(buf, key);
	const char *s, *e;
	int n;

	if (!p)
		return 0;
	s = p;
	while (s > buf && s[-1] != '\n')
		s--;
	e = p;
	while (*e && *e != '\n')
		e++;
	n = (int)(e - s);
	if (n > outsz - 1)
		n = outsz - 1;
	memcpy(out, s, n);
	out[n] = 0;
	return 1;
}

/* beyond1q: 取 dmesg 里含 key 的最后 N 条行，剥掉 "<3>[ 0.185] dev: " 前缀，
 * 只保留 "beyond1q:" 之后的内容（没有该标记就保留原行），并限制在一行内。
 * 这样每行只占屏幕一行，不会被 90 列截断，也不会把环形缓冲挤爆。
 */
static int find_lines_tail(const char *buf, const char *key, char out[][100], int n)
{
	const char *p = buf;
	int cnt = 0;

	while (*p) {
		const char *e = p;
		char tmp[256];
		const char *use;
		int m;

		while (*e && *e != '\n')
			e++;
		m = (int)(e - p);
		if (m > (int)sizeof(tmp) - 1)
			m = (int)sizeof(tmp) - 1;
		memcpy(tmp, p, m);
		tmp[m] = 0;

		if (strstr(tmp, key)) {
			char *slot = out[cnt % n];

			use = strstr(tmp, "beyond1q: ");
			if (!use)
				use = tmp;
			snprintf(slot, 100, "%s", use);
			cnt++;
		}
		if (!*e)
			break;
		p = e + 1;
	}
	return cnt;
}

/* 读一个小文本文件的第一行到 out（去掉换行） */
static int read_text(const char *path, char *out, int outsz)
{
	int fd, n;
	char *p;

	fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	n = read(fd, out, outsz - 1);
	close(fd);
	if (n <= 0)
		return -1;
	out[n] = 0;
	p = strchr(out, '\n');
	if (p)
		*p = 0;
	return 0;
}

/* v78 诊断辅助 */
/* v78：整份读进来，不像 read_text 那样只留第一行（/proc/interrupts 要全文） */
static int read_all(const char *path, char *out, int outsz)
{
	int fd, n;

	fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	n = read(fd, out, outsz - 1);
	close(fd);
	if (n <= 0)
		return -1;
	out[n] = 0;
	return n;
}

static int count_prefix(const char *dir, const char *pfx)
{
	DIR *d = opendir(dir);
	struct dirent *de;
	int n = 0;
	size_t l = strlen(pfx);

	if (!d)
		return -1;
	while ((de = readdir(d))) {
		if (!strncmp(de->d_name, pfx, l))
			n++;
	}
	closedir(d);
	return n;
}

static const char *line_of(const char *buf, const char *key)
{
	const char *p = strstr(buf, key);

	if (!p)
		return NULL;
	while (p > buf && p[-1] != '\n')
		p--;
	return p;
}

/* " 13: 1234 0 0 ..." -> 1234（取 CPU0 那一列，够用了） */
static unsigned long first_num(const char *line)
{
	const char *p = strchr(line, ':');
	unsigned long v = 0;

	if (!p)
		return 0;
	p++;
	while (*p == ' ' || *p == '\t')
		p++;
	while (*p >= '0' && *p <= '9')
		v = v * 10 + (unsigned long)(*p++ - '0');
	return v;
}

/* 一行说清三件事：时钟事件在不在、ttyGS 建没建、两个中断 2 秒内有没有涨 */
/* beyond1q: 数某个 platform driver 目录里绑上的设备，并取第一个名字。
 * 这样能直接从 sysfs 判断 rpmh-rsc / cmd-db 是否真的 probe 成功，
 * 不依赖 dmesg 里被 init 清屏前的那几行。
 */
static int drv_dev_count(const char *drv, char *first, int fsz)
{
	DIR *d = opendir(drv);
	struct dirent *de;
	int n = 0;

	if (first && fsz)
		first[0] = 0;
	if (!d)
		return -1;
	while ((de = readdir(d))) {
		if (de->d_name[0] == '.')
			continue;
		if (!strcmp(de->d_name, "bind") || !strcmp(de->d_name, "unbind") ||
		    !strcmp(de->d_name, "uevent") || !strcmp(de->d_name, "module") ||
		    !strcmp(de->d_name, "drivers_autoprobe") ||
		    !strcmp(de->d_name, "drivers_probe"))
			continue;
		if (first && !first[0])
			snprintf(first, fsz, "%s", de->d_name);
		n++;
	}
	closedir(d);
	return n;
}

static void diag_line(char *out, int outsz)
{
	char *ib = malloc(1 << 15);
	unsigned long a1 = 0, a2 = 0, d1 = 0, d2 = 0;
	const char *lp;
	int cev = count_prefix("/sys/devices/system/clockevents", "clockevent");
	int tgs = count_prefix("/sys/class/tty", "ttyGS");

	if (ib) {
		read_all("/proc/interrupts", ib, (1 << 15) - 1);
		lp = line_of(ib, "arch_timer");
		if (lp)
			a1 = first_num(lp);
		lp = line_of(ib, "dwc3");
		if (lp)
			d1 = first_num(lp);
		busy_ms(2000);
		read_all("/proc/interrupts", ib, (1 << 15) - 1);
		lp = line_of(ib, "arch_timer");
		if (lp)
			a2 = first_num(lp);
		lp = line_of(ib, "dwc3");
		if (lp)
			d2 = first_num(lp);
		free(ib);
	}
	snprintf(out, outsz, "cev=%d ttyGS=%d at %lu>%lu dw %lu>%lu",
		 cev, tgs, a1, a2, d1, d2);
}

static void bq_emit(char *dst, int dstsz, int *used, const char *s, int m);
/* 只保留命中 keys 的最后 maxl 行，按原顺序写进 dst */
static int digest_last(char *dst, int dstsz, const char *buf,
		       const char *const *keys, int maxl)
{
	int total = 0, idx = 0, used = 0;
	const char *p = buf;

	for (;;) {
		const char *e = p;
		char tmp[256];
		int n, i, hit = 0;

		if (!*p)
			break;
		while (*e && *e != '\n')
			e++;
		n = (int)(e - p);
		if (n > (int)sizeof(tmp) - 1)
			n = (int)sizeof(tmp) - 1;
		memcpy(tmp, p, n);
		tmp[n] = 0;
		for (i = 0; keys[i]; i++) {
			if (strstr(tmp, keys[i])) {
				hit = 1;
				break;
			}
		}
		/* 兜底：自己打的点一律上屏，避免再被 keys 过滤掉 */
		if (!hit && strstr(tmp, "beyond1q: "))
			hit = 1;
		if (hit) {
			if (idx >= total - maxl && total >= maxl)
				bq_emit(dst, dstsz, &used, p, (int)(e - p));
			total++;
		}
		idx++;
		if (!*e)
			break;
		p = e + 1;
	}

	if (total < maxl) {
		/* 匹配行不足 maxl：重来一遍，全放 */
		int got = 0;

		used = 0;
		p = buf;
		for (;;) {
			const char *e = p;
			char tmp[256];
			int n, i, hit = 0;

			if (!*p)
				break;
			while (*e && *e != '\n')
				e++;
			n = (int)(e - p);
			if (n > (int)sizeof(tmp) - 1)
				n = (int)sizeof(tmp) - 1;
			memcpy(tmp, p, n);
			tmp[n] = 0;
			for (i = 0; keys[i]; i++) {
				if (strstr(tmp, keys[i])) {
					hit = 1;
					break;
				}
			}
			/* 兜底：自己打的点一律上屏，避免再被 keys 过滤掉 */
			if (!hit && strstr(tmp, "beyond1q: "))
				hit = 1;
			if (hit && got < maxl) {
				bq_emit(dst, dstsz, &used, p, (int)(e - p));
				got++;
			}
			if (!*e)
				break;
			p = e + 1;
		}
	}

	dst[used] = 0;
	return used;
}

/* v133: 上屏助手 —— 一行超过 88 列就折行（尽量在空格处断），
 * 并且在有 "beyond1q: " 时把时间戳/设备前缀整体砍掉，
 * 让自家打点的内容从第 0 列开始，不再被前缀吃掉半行。
 * 这样"打点显示不全"从"每次改短字符串"变成"显示层统一处理"。
 */
static void bq_emit(char *dst, int dstsz, int *used, const char *s, int m)
{
	int off = 0;

	if (m > 0) {
		const char *bq = strstr(s, "beyond1q: ");

		if (bq && bq < s + m)
			off = (int)(bq - s);
	}
	if (off >= m)
		return;
	m -= off;
	s += off;

	while (m > 0) {
		int n = m;

		if (n > 88) {
			int k = 88;

			while (k > 40 && s[k] != ' ')
				k--;
			n = (k > 40) ? k : 88;
		}
		if (*used + n + 1 >= dstsz)
			break;
		memcpy(dst + *used, s, n);
		*used += n;
		dst[(*used)++] = '\n';
		s += n;
		m -= n;
	}
}

/* 摘要：把所有命中 keys 的行按出现顺序抄进 dst，最多 maxl 行，重复行只留一份 */
static int digest(char *dst, int dstsz, const char *buf, const char *const *keys,
		  int maxl)
{
	int used = 0, cnt = 0;
	const char *p = buf, *last = NULL;

	while (*p && cnt < maxl) {
		const char *s = p, *e = p;
		char tmp[256];
		int n, i, hit = 0;

		while (*e && *e != '\n')
			e++;
		n = (int)(e - s);
		if (n > (int)sizeof(tmp) - 1)
			n = (int)sizeof(tmp) - 1;
		memcpy(tmp, s, n);
		tmp[n] = 0;

		for (i = 0; keys[i]; i++) {
			if (strstr(tmp, keys[i])) {
				hit = 1;
				break;
			}
		}
		/* 兜底：自己打的点一律上屏，避免再被 keys 过滤掉 */
		if (!hit && strstr(tmp, "beyond1q: "))
			hit = 1;
		if (hit && s != last) {
			bq_emit(dst, dstsz, &used, s, (int)(e - s));
			cnt++;
			last = s;
		}
		if (!*e)
			break;
		p = e + 1;
	}
	dst[used] = 0;
	return used;
}

/* 找最后 want 行的起点（用于只显示 dmesg 末尾） */
static const char *tail_start(const char *buf, int want)
{
	int len = (int)strlen(buf);
	int i, cnt = 0;

	for (i = len - 1; i >= 0; i--) {
		if (buf[i] != '\n')
			continue;
		if (i == len - 1)
			continue;
		if (++cnt == want)
			return buf + i + 1;
	}
	return buf;
}









static int log_filter(const char *text, int len, char *out, int outsz)
{
	const char *p = text;
	int used = 0;
	int window = 0;

	while (p < text + len && used < outsz - 2) {
		const char *e = memchr(p, '\n', text + len - p);
		int l = e ? (int)(e - p) : (int)(text + len - p);
		int keep = 0;
		char tmp[256];
		int tl = l < (int)sizeof(tmp) - 1 ? l : (int)sizeof(tmp) - 1;

		memcpy(tmp, p, tl);
		tmp[tl] = 0;
		if (strcasestr(tmp, "dwc3") || strcasestr(tmp, "udc") ||
		    strcasestr(tmp, "usb") || strcasestr(tmp, "phy") ||
		    strcasestr(tmp, "error") || strcasestr(tmp, "fail") ||
		    strcasestr(tmp, "beyond1q") || strcasestr(tmp, "warning") ||
		    strcasestr(tmp, "call trace") || strcasestr(tmp, "cut here") ||
		    strcasestr(tmp, "oops") || strcasestr(tmp, "bug") ||
		    strcasestr(tmp, "unable to handle") || strcasestr(tmp, "pc :") ||
		    strcasestr(tmp, "lr :"))
			window = 24;

		if (window > 0) {
			keep = 1;
			window--;
		}

		if (keep) {
			int c = l < outsz - used - 2 ? l : outsz - used - 2;
			memcpy(out + used, p, c);
			used += c;
			out[used++] = '\n';
		}
		p = e ? e + 1 : text + len;
	}
	return used;
}













/* v200: 只读探测 APSS 看门狗（DT: watchdog@17c10000, qcom,apss-wdt-sm8150）。
 * 目的不是驱动它，而是回答一个问题：放手不管时，SoC 是被谁按掉重启的。
 * 先把寄存器读出来看 en/status/bite，再决定要不要喂。
 * 逐个值往后追加打印 —— 万一读到某个偏移就重启，也能看出死在第几个。
 */
static void wdt_probe(void)
{
	int fd, i;
	void *m;
	volatile u32 *r;
	char buf[96];

	fd = open("/dev/mem", O_RDONLY);
	if (fd < 0) {
		return;
	}
	m = mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, (off_t)0x17c10000UL);
	if (m == MAP_FAILED) {
		close(fd);
		return;
	}
	r = m;
	snprintf(buf, sizeof(buf), "wdt");
	for (i = 0; i < 6; i++) {
		char t[16];

		snprintf(t, sizeof(t), " %x", r[i]);
		strncat(buf, t, sizeof(buf) - strlen(buf) - 1);
	}
	munmap(m, 4096);
	close(fd);
}

/* v200: 喂狗。qcom-wdt 的踢法是往 WDT_RST(0x4) 写 1。 */
static int wdt_pet(void)
{
	static volatile u32 *base;
	static int fd = -2;

	if (fd == -2) {
		void *m;

		fd = open("/dev/mem", O_RDWR | O_SYNC);
		m = (fd >= 0) ? mmap(NULL, 4096, PROT_READ | PROT_WRITE,
				     MAP_SHARED, fd, (off_t)0x17c10000UL)
			      : MAP_FAILED;
		base = (m == MAP_FAILED) ? NULL : m;
	}
	if (!base)
		return -1;
	base[1] = 1; /* WDT_RST = 0x4 */
	return 0;
}

/* v202: 把 deferred probe 名单打出来。
 * D 步进已经证明死点是"DEPCMD 发出去之后命令不完成"，那就必须先回答
 * 一件事：dwc3 的胶水层（a600000.ssusb）到底绑定成功了没有。
 * 如果它还挂在 deferred 里，就说明 USB30 的电源域/时钟从来没被打开过，
 * 控制器只是"寄存器还能读"的半死状态 —— 那样问题根本不在 gadget 代码里。
 */
static void dump_deferred(void)
{
	int fd, n, i = 0, e, l, row = 27;
	char b[1024], one[80];

	mkd("/sys/kernel/debug");
	mount("debugfs", "/sys/kernel/debug", "debugfs", 0, NULL);
	fd = open("/sys/kernel/debug/devices_deferred", O_RDONLY);
	if (fd < 0) {
		return;
	}
	n = read(fd, b, sizeof(b) - 1);
	close(fd);
	if (n <= 0) {
		return;
	}
	b[n] = 0;
	while (i < n && row < 33) {
		e = i;
		while (e < n && b[e] != '\n')
			e++;
		l = e - i;
		if (l > 60)
			l = 60;
		memcpy(one, b + i, l);
		one[l] = 0;
		i = e + 1;
	}
}

/* v209: USB 这一坨到底被没被供上时钟/电源。
 * 依据：dwc3 的寄存器（从口）读得到、所有需要主人口的操作（TRB 读、
 * 事件写）全 hang —— 这种"从口活、主口死"的分裂，最常见的来源就是
 * 主子两口分属不同时钟/电源域，而主人口那一侧的时钟根本没使能。
 * 纯读，不动任何硬件。
 */
/* v212: 屏幕上直接写"现在跑的到底是哪棵设备树"。
 * 起因：一直以为跑的是自己编的 beyond1q.dtb，实际 boot.img 里封装的是
 * stock/kernel_dtb_stock_mem.bin（原厂 4.14 那棵，里面 0 处 samsung,beyond1q）。
 * 这种事以后不靠推断，直接在屏上看。
 */
static void dump_dt_id(void)
{
	char b[256], s[128];
	int i, n;

	n = rd_file("/sys/firmware/devicetree/base/model", b, sizeof(b) - 1);
	if (n > 0) {
		for (i = 0; i < n; i++)
			if ((unsigned char)b[i] < 32)
				b[i] = ' ';
		b[n] = 0;
		snprintf(s, sizeof(s), "dt %s", b);
	} else {
	}

	/* v213: 决定性标记 —— 这版跑的到底是哪棵树。
	 * v214 起 bootloader 那侧照旧喂原厂树，自建树由内核自己在 unflatten
	 * 之前换上去（setup.c: bq_swap_live_tree），所以判据改成自建 DTS 独有的
	 * bq,own-tree 属性：它只会出现在我们这棵树上。 */

	n = rd_file("/sys/firmware/devicetree/base/compatible", b, sizeof(b) - 1);
	if (n > 0) {
		for (i = 0; i < n; i++)
			if ((unsigned char)b[i] < 32)
				b[i] = ' ';
		b[n] = 0;
		snprintf(s, sizeof(s), "dc %s", b);
	}
}

/* v204: 读一个 sysfs 文件，去掉尾部换行。返回长度，失败 -1。 */
static int rd_file(const char *path, char *buf, int n)
{
	int fd, r;

	fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	r = read(fd, buf, n - 1);
	close(fd);
	if (r < 0)
		return -1;
	buf[r] = 0;
	while (r > 0 && (buf[r - 1] == '\n' || buf[r - 1] == '\r'))
		buf[--r] = 0;
	return r;
}

/* v204: dwc3 那一行的中断计数。插拔/复位/Setup 都会让它跳。 */
static unsigned long irq_count_dwc3(void)
{
	static char b[4096];
	char *line, *nl, *p;
	int fd, n;
	unsigned long v = 0;

	fd = open("/proc/interrupts", O_RDONLY);
	if (fd < 0)
		return 0;
	n = read(fd, b, sizeof(b) - 1);
	close(fd);
	if (n <= 0)
		return 0;
	b[n] = 0;
	for (line = b; line && *line; line = nl ? nl + 1 : NULL) {
		nl = strchr(line, '\n');
		if (nl)
			*nl = 0;
		/* 中断名字是最后一列：只认以 dwc3 结尾的那行，
		 * 排掉 qcom_dwc3 HS / SS / DM_HS / DP_HS（count 永远是 0） */
		p = line + strlen(line);
		while (p > line && p[-1] == ' ')
			p--;
		if (p - line < 4 || strncmp(p - 4, "dwc3", 4))
			continue;
		p = strchr(line, ':');
		if (!p)
			continue;
		p++;
		while (*p == ' ')
			p++;
		while (*p >= '0' && *p <= '9')
			v = v * 10 + (unsigned long)(*p++ - '0');
		break;
	}
	return v;
}



static void listdir(const char *path)
{
	DIR *d = opendir(path);
	struct dirent *de;

	out("== %s ==\n", path);
	if (!d) {
		out("  (opendir failed: %s)\n", strerror(errno));
		return;
	}
	while ((de = readdir(d))) {
		if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
			continue;
		out("  %s\n", de->d_name);
	}
	closedir(d);
}

static void cat_file(const char *path, int maxlen)
{
	char buf[4096];
	int fd = open(path, O_RDONLY);
	int n, total = 0;

	if (fd < 0) {
		out("%s: open failed: %s\n", path, strerror(errno));
		return;
	}
	while ((n = read(fd, buf, sizeof(buf))) > 0 && total < maxlen) {
		if (total + n > maxlen)
			n = maxlen - total;
		if (out_fd != 1)
			write(out_fd, buf, n);
		write(1, buf, n);
		total += n;
	}
	close(fd);
}

static void dump_pstore(void)
{
	DIR *d;
	struct dirent *de;
	char p[256];

	out("\n===== PSTORE =====\n");
	d = opendir("/sys/fs/pstore");
	if (!d) {
		out("no /sys/fs/pstore: %s\n", strerror(errno));
		return;
	}
	while ((de = readdir(d))) {
		if (de->d_name[0] == '.')
			continue;
		snprintf(p, sizeof(p), "/sys/fs/pstore/%s", de->d_name);
		out("\n----- %s -----\n", de->d_name);
		cat_file(p, 512 * 1024);
		out("\n----- end %s -----\n", de->d_name);
	}
	closedir(d);
}


int main(void)
{
	struct utsname u;
	char *buf;
	int len;
	int drawn = 0;

	mkdir("/proc", 0755);
	mkdir("/sys", 0755);
	mkdir("/dev", 0755);
	mkdir("/run", 0755);
	/* v288: initramfs 里没有 /tmp（实测 open("/tmp/x") 直接 ENOENT），
	 * 守门员的状态文件、以后的各种 pid/lock 都要往这里放，先建出来。 */
	mkdir("/tmp", 01777);
	/* usr/bq-elf-init（/init launcher）已经挂好 devtmpfs、proc、sysfs、
	 * tmpfs /tmp；这里只补挂 /run 与 devpts，保证每个挂载点只有一个实例，
	 * cmd_boot 再把整套 MS_MOVE 进 /newroot。 */
	mount("tmpfs", "/run", "tmpfs", 0, "mode=755");
	mkdir("/dev/pts", 0755);
	mount("devpts", "/dev/pts", "devpts", 0, "mode=0620,ptmxmode=0666");

	/* v281: devtmpfs 并没有替我们建 VT 节点（实测只有 /dev/tty0，
	 * /dev/tty1 不存在），屏幕控制台 open("/dev/tty1") 直接 ENOENT，
	 * 于是屏上永远不出字。VT 字符设备是固定编号：主 4，次号 = N。 */
	if (access("/dev/tty0", F_OK))
		mknod("/dev/tty0", S_IFCHR | 0600, makedev(4, 0));
	if (access("/dev/tty1", F_OK))
		mknod("/dev/tty1", S_IFCHR | 0600, makedev(4, 1));
	/* v285: /dev/vcs1 = VT1 的文本回读窗口（主 7，次 1） */
	if (access("/dev/vcs1", F_OK))
		mknod("/dev/vcs1", S_IFCHR | 0600, makedev(7, 1));

	/* v282: 关掉内核往 VT 的洪水。
	 * ABL 在 cmdline 里硬塞了 ignore_loglevel（我们改不掉），于是每条
	 * printk 都往"当前 VT"写，而我们已经把活动 VT 切到 1 —— 屏上控制台
	 * 被启动日志一行行冲走，提示符根本留不住（每滚一行还要拷 17MB）。
	 * 这个开关在 sysfs 里是可写的，关掉之后 console_loglevel 生效，
	 * 这里收到 1（只留 emerg）；日志照旧进 dmesg 环，dmesg 命令能查。
	 */
	/* v300: 不再掐 printk。之前这两行把 console_loglevel 压到 1，
	 * 0.55s 以后所有 dev_err 都进不了 console-ramoops，调试全靠猜。
	 * 现在保持 ABL 的 ignore_loglevel=Y，全量日志进 pstore console。 */
	/* wr("/sys/module/printk/parameters/ignore_loglevel", "N"); */
	/* wr("/proc/sys/kernel/printk", "1 4 1 7"); */
	mkdir("/sys/fs/pstore", 0755);
	mount("pstore", "/sys/fs/pstore", "pstore", 0, NULL);

	/* fix3f: 取证必须排在一切判据前面。
	 * Sprint 4.0: 这里原本无条件把 boot-fail 清 0，等于把
	 * bq_autoboot() 的 fail>=2 刹车彻底废掉（每次重启都被清零，
	 * 失败就无限重进 Debian）。改为基于 boot-attempt/boot-ok 对账：
	 *   attempt + boot-ok      -> 上一轮成功（异常窗口）：fail=0，清 attempt
	 *   attempt + !boot-ok     -> 上一轮未报到（panic/卡死/PID1 退出后
	 *                             由 panic=30 自动重启）：fail+1，清 attempt
	 *   !attempt + boot-ok     -> 正常重启（ready 侧已清 attempt）：fail=0
	 *   !attempt + !boot-ok    -> 停在 initramfs：保持 fail 原值（尊重刹车）
	 */
	{
		int mr;

		mkdir("/data", 0755);
		errno = 0;
		mr = bq_data_mount();
		klog("BQ_INIT early mount /data r=%d errno=%d\n", mr, errno);
		if (mr == 0 || errno == EBUSY) {
			int att = access("/data/boot-attempt", F_OK) == 0;
			int ok = access("/data/boot-ok", F_OK) == 0;

			if (att) {
				char fb[24];
				unsigned long nf = 0;
				char ob[24];
				int n2, fd;

				if (ok) {
					nf = 0;
				} else {
					if (rd_file("/data/boot-fail", fb,
						    sizeof(fb)) > 0)
						nf = strtoul(fb, NULL, 10);
					nf++;
					/* Previous Ubuntu attempt never confirmed via
					 * bq-ready: make Debian the sticky fallback. */
					if (access("/data/ubuntu-attempt",
						   F_OK) == 0) {
						int uf = open("/data/ubuntu-fallback",
							      O_WRONLY | O_CREAT | O_TRUNC,
							      0644);

						if (uf >= 0)
							close(uf);
						unlink("/data/ubuntu-attempt");
						klog("BQ_INIT ubuntu attempt failed -> ubuntu-fallback\n");
					}
				}
				unlink("/data/boot-attempt");
				fd = open("/data/boot-fail",
					  O_WRONLY | O_CREAT | O_TRUNC, 0644);
				if (fd >= 0) {
					n2 = snprintf(ob, sizeof(ob), "%lu\n", nf);
					if (write(fd, ob, n2) < 0)
						;
					close(fd);
				}
				klog("BQ_INIT boot accounting: att=1 ok=%d fail=%lu\n",
				     ok, nf);
			} else if (ok) {
				int fd = open("/data/boot-fail",
					      O_WRONLY | O_CREAT | O_TRUNC, 0644);

				if (fd >= 0) {
					if (write(fd, "0\n", 2) < 0)
						;
					close(fd);
				}
				klog("BQ_INIT boot accounting: clean ok, fail=0\n");
			} else {
				klog("BQ_INIT boot accounting: no markers, keep fail\n");
			}
		}
	}
	if (access("/dev/console", F_OK))
		mknod("/dev/console", S_IFCHR | 0600, makedev(5, 1));

	/* v274: 先判断有没有 framebuffer 驱动（simplefb+fbcon） */

	/* v164: 从这里开始一个字节都不许往 tty 写 */
	g_no_console = 1;

	/* v35 boot marker: dark green means /init is executing */

	out_fd = 1;
	out("\n\n############################################\n");
	out("#  beyond1q 5.10.276 initramfs is ALIVE     #\n");
	out("############################################\n\n");

	/* v37 stage marker: red = about to run setup_usb_acm */

	/* v80：先把底色画出来，再去碰 ttyGS0。
	 * 绿=setup 返回成功，蓝=setup 失败。之前是先写 tty 再画，
	 * 写阻塞时连这个标记都看不到。
	 */
	if (setup_usb_acm() >= 0) {
		/* v164: 绝不在这里写 ttyGS0。主机不读 IN 端点时
		 * write() 会永远不返回，整个 init 就停在这里。
		 * 输出全部走 framebuffer，等摘要画完再说。
		 */
	} else {
	}

	/* v197: 进度梯移到最前面 —— 上一版把它放在 usleep 之后，而 init 恰好
	 * 卡在 usleep 上，梯子一级都没画，等于没测。
	 * 现在 S3 一出来就开始爬：每步纯自旋 + 涂一条白带，不碰 /proc、不睡眠，
	 * 数出几条白带就是系统（以及屏幕）又活了多久。
	 */
	/* v201: 进度梯退役。
	 * 它的历史作用是"数出系统还活了多久"，现在这件事由下面每 250ms 重画的
	 * T= 计数承担，而且粒度细 20 倍；留着它只会把 D 步进标记挤到看不见的地方，
	 * 还白烧 8 秒启动时间，让真正要看的 USB 那一段来得更晚。
	 */


	/* v170: tick 到底停在哪一刻 —— 直接看内核自己怎么说。
	 * /proc/interrupts 里 arch_timer 那一行的计数如果不再涨，就是中断没了；
	 * /proc/timer_list 里 clockevent 的 next event 能看出它有没有被重新装载。
	 */
	{
		char b[512], one[160];
		int r, i = 0, n = 0, e, l;

		r = bqread_all("/proc/bqtime", b, sizeof(b));
		if (r <= 0) {
			snprintf(b, sizeof(b), "read=%d", r);
			r = (int)strlen(b);
		}
		while (i < r && n < 5) {
			e = i;
			while (e < r && b[e] != 10)
				e++;
			l = e - i;
			if (l > 150)
				l = 150;
			memcpy(one, b + i, l);
			one[l] = 0;
			n++;
			i = e + 1;
		}
	}

	/* v194: init 侧不再自旋、不再二次读 /proc、不再睡眠。
	 * 上一版所有"停住"都停在这三件事上，把内核那两台画手也一起遮住了。
	 * 现在用户态只留一句"我活着"，之后彻底沉默，屏幕全交给内核。
	 */

	/* v195: 先问帧缓冲——内核那 12 行（8..19）到底有没有被写进去。
	 * fff = 全有；0 = 内核 ADS 的写根本没落在屏幕上（坐标/映射问题）。 */

	/* v195: 用户态睡眠单独验。R5 出现 = 睡醒了；停在 W3 = 真睡死。 */
	usleep(200000);

	/* v200: 先看一眼看门狗有没有被 bootloader 上膛。只读。 */
	wdt_probe();

	/* v202: 谁还在 deferred，特别是 a600000.ssusb 在不在。 */
	dump_deferred();
	dump_dt_id();


	/* v200: 挂 UDC 这件事交给子进程去做，PID1 留在外面当活体探针。
	 * 上一版 usb_connect() 直接写在 PID1 里，卡住之后没人再画一笔，
	 * 于是"内核还活着只是这一句卡住"和"整机已经死了"在屏幕上长得一模一样，
	 * 白白浪费一轮刷机。现在 PID1 每 250ms 在 25 行打一个计数：
	 * 计数还在涨 = 内核活着、dwc3 那一句死等；计数冻结 = CPU 真停了。
	 * 攒够 1 秒才开始喂狗，这样"喂的那一刻就重启"能被单独识别出来。
	 */
	{
		int pid = fork();
		int i;
		char s[96];
		char last_st[48] = "";
		int ev = 0;

		if (pid == 0) {
			/* fix3k: 取证不再赌时间点。
			 * fix3j 把 bring-up 挪到 34s，结果 30s 那一步自己先卡死了，
			 * 整个实验等于没跑。现在的做法是：跑完立刻触发 panic，
			 * 让 gadget 全过程成为 dmesg-ramoops 尾部的最后几 KB。 */
			klog("BQ_INIT PHASE_BEGIN pid=%d\n", (int)getpid());
			usb_connect();
			klog("BQ_INIT PHASE_END\n");
			/* fix3u: 真枚举上了就别再自杀——上一版会在 3.9s 无条件 sysrq，
			 * 正好把主机枚举打断。只有没配置成功时才需要 panic 取现场。 */
			if (udc_is_configured()) {
				klog("BQ_INIT KEEPALIVE udc configured, no panic\n");
				for (;;)
					usleep(1000000);
			}
			wr("/proc/sys/kernel/sysrq", "1");
			wr("/proc/sysrq-trigger", "c");
			for (;;)
				usleep(1000000);
		}		if (pid < 0) {
			usb_connect();
			for (;;)
				usleep(1000000);
		}
		con_spawn();	/* v247: 控制台由 PID1 直接 fork 并看管 */
	netd_spawn();
		if (g_fbcon)	/* v274: 屏上控制台优先，活动 VT 切到 1 */
			bq_vt_switch(1);
		/* fix3f: 本轮只做 USB 取证，先不进 Debian ——
		 * 一进 Debian 这个 initrd 就没了，日志循环也跟着没了。 */
		bq_autoboot();	/* fix3z29: 默认自动进 Debian；/data/noauto、boot-fail>=2 或可选 /data/boot-delay 窗口内敲 stay 可拦 */
		for (i = 0;; i++) {
			char st[48] = "?", sp[24] = "?";
			unsigned long ms = (unsigned long)i * 250;

			if (i >= 4)
				wdt_pet();
			/* v286: 每 10 秒过一次电池守门员（i 是 250ms 计数） */
			if ((i % 40) == 0)
				bq_batt_gov();
			/* fix3k: /data/bq-dmesg.txt 这条通道三次实测都是 0 字节，
			 * 而且 30 秒那次调用本身就可能是卡死点，整段删掉。 */
			/* fix3g: 30 秒还没 enumerated，就自己把内核日志钉进
			 * pstore 的 dmesg 区。理由：console-ramoops 这条通道
			 * 每轮都在 5.88s 附近断掉、而且被多 CPU 写乱；
			 * 唯一被证明完整可用的是 dmesg-ramoops（fix3e 拿到
			 * 39KB），而它只在 panic 时落盘。与其等一次意外 panic
			 * 把现场带走，不如到点主动叫一次。 */
			/* fix3p: 子进程被 oops 打死时它自己走不到 sysrq，
			 * PID1 兜底在 15 秒替它触发一次，保证每轮都有现场。
			 * （不写 /data —— 那条通道是 fix3k 拆掉的卡死点。） */
			if (i == 60 && !udc_is_configured()) {
				con_puts("BQ: 15s, pid1 fallback sysrq\r\n");
				wr("/proc/sys/kernel/sysrq", "1");
				wr("/proc/sysrq-trigger", "c");
			}
			/* v291: usb0 一出现就配地址（2 秒看一次，配好就停） */
			if ((i % 8) == 0)
				bq_net_up();
			/* fix3z: UFS 是异步扫出来的，0.6s 那次早期挂载必然 ENOENT。
			 * 这里每 500ms 试一次：扫到了就补齐 sda/sdaN 设备节点，
			 * 再按 PARTNAME=userdata 挂 /data（f2fs 优先、ext4 兜底），
			 * 成功后不再重试；连续失败三次也停手，避免刷屏。 */
			if (!g_ufs_done && (i % 2) == 0) {
				int np = 0;

				if (bq_ufs_ready(&np) == 0) {
					int mr = bq_data_mount();

					klog("BQ_INIT ufs ready parts=%d data_mnt=%d\n",
					     np, mr);
					con_printf("ufs: parts=%d data=%d\r\n", np,
						   mr);
					if (mr == 0 || ++g_ufs_try >= 3)
						g_ufs_done = 1;
				}
			}
			/* 控制台子进程死了就再起一个（每 250ms 看一次） */
			if (g_con_pid > 0 &&
			    waitpid(g_con_pid, NULL, WNOHANG) == g_con_pid) {
				g_con_pid = -1;
				con_spawn_dev("/dev/ttyGS0");
			}
			/* v274: 屏幕控制台同样看管 */
			if (g_con2_pid > 0 &&
			    waitpid(g_con2_pid, NULL, WNOHANG) == g_con2_pid) {
				g_con2_pid = -1;
				con_spawn_dev("/dev/tty1");
			}
			/* fix3z12: netd 同样看管，进程没了就重开 */
			if (g_netd_pid > 0 &&
			    waitpid(g_netd_pid, NULL, WNOHANG) == g_netd_pid) {
				g_netd_pid = -1;
				netd_spawn();
			}
			snprintf(s, sizeof(s), "T=%lums pet=%d", ms,
				 i >= 4 ? i - 3 : 0);

			/* v204: 把 UDC 的对外状态直接摆在屏上。
			 * 插上电脑那一刻，state 会从 "not attached" 变成
			 * "powered"/"addressed"/"configured"，speed 也会跟着变；
			 * 中途复位/掉线则能看到它退回去。这样"主机到底认没认到设备"
			 * 不需要看电脑，看手机屏就够。
			 */
			if (rd_file("/sys/class/udc/a600000.dwc3/state",
				    st, sizeof(st)) < 0)
				strcpy(st, "no-sysfs");
			if (rd_file("/sys/class/udc/a600000.dwc3/current_speed",
				    sp, sizeof(sp)) < 0)
				strcpy(sp, "?");
			snprintf(s, sizeof(s), "UDC=%s", st);
			snprintf(s, sizeof(s), "SPD=%s IRQ=%lu", sp,
				 irq_count_dwc3());
			if (strcmp(st, last_st)) {
				snprintf(s, sizeof(s), "EV%d %s", ++ev, st);
				strncpy(last_st, st, sizeof(last_st) - 1);
			}
			usleep(250000);
		}
	}

	return 0;
}
