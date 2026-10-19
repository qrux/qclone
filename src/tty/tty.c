/* tty.c: see tty.h. */
#include "tty/tty.h"

#include <fcntl.h>
#include <unistd.h>

int tty_open(void)
{
	int fd = open("/dev/tty", O_WRONLY | O_NOCTTY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	/* isatty(3) asks for the terminal's settings, as ui.IsTerminal does. */
	if (!isatty(fd)) {
		close(fd);
		return -1;
	}
	return fd;
}
