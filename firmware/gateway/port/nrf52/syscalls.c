/*
 * newlib system calls for the nRF52 ports (gateway and DK lock). Nothing here
 * has files or processes; these stubs replace libnosys's versions, which
 * work the same but make the linker print "_write is not implemented and
 * will always fail" for each one and bury real link errors.
 */
#include <errno.h>
#include <sys/stat.h>
#include <sys/types.h>

int _close(int fd) { (void)fd; errno = EBADF; return -1; }
int _fstat(int fd, struct stat *st) { (void)fd; st->st_mode = S_IFCHR; return 0; }
int _getpid(void) { return 1; }
int _isatty(int fd) { (void)fd; return 1; }
int _kill(int pid, int sig) { (void)pid; (void)sig; errno = EINVAL; return -1; }
off_t _lseek(int fd, off_t off, int whence) { (void)fd; (void)off; (void)whence; return 0; }
int _read(int fd, char *buf, int n) { (void)fd; (void)buf; (void)n; return 0; }
int _write(int fd, const char *buf, int n) { (void)fd; (void)buf; return n; }
