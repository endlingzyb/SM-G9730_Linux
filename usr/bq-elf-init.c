#include <stddef.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/mount.h>

static void wr(const char *path, const char *s, size_t n)
{
	int fd = open(path, O_WRONLY);
	if (fd < 0)
		return;
	if (write(fd, s, n) < 0) {
		/* ignore: the next channel still carries the marker */
	}
	close(fd);
}

static void kv(const char *s, size_t n)
{
	wr("/dev/kmsg", s, n);
}

static void pm(const char *s, size_t n)
{
	wr("/dev/pmsg0", s, n);
}

#define M(s) s, sizeof(s) - 1

int main(void)
{
	char *argv[] = { "bq-init", NULL };
	char *envp[] = { "HOME=/", "TERM=linux", NULL };

	/* KERN_DEBUG: keeps the sentinel in dmesg without painting initramfs
	 * plumbing onto the standard DRM boot console (console_loglevel=7). */
	kv(M("<7>BQ_ELF_INIT_START\n"));
	mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
	mount("proc", "/proc", "proc", 0, NULL);
	mount("sysfs", "/sys", "sysfs", 0, NULL);
	mount("tmpfs", "/tmp", "tmpfs", 0, NULL);
	kv(M("<7>BQ_ELF_MOUNTS_OK\n"));
	pm(M("BQ_PMSG_INIT_START\n"));
	pm(M("BQ_PMSG_MOUNTS_OK\n"));
	pm(M("BQ_PMSG_BEFORE_EXEC\n"));
	kv(M("<7>BQ_ELF_BEFORE_EXEC\n"));

	execve("/bq-init", argv, envp);
	kv(M("<7>BQ_ELF_EXEC_FAILED\n"));
	pm(M("BQ_PMSG_EXEC_FAILED\n"));
	for (;;)
		pause();
	return 0;
}