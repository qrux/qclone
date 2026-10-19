/* term_unix.c: the terminal's ioctls. Go's term_darwin.go and term_linux.go
 * only named the get-termios ioctl for each system (TIOCGETA, TCGETS);
 * tcgetattr(3) is that same ioctl, so one file serves both. */
#include "ui/internal.h"

#include <sys/ioctl.h>
#include <termios.h>

bool ui_is_terminal(int fd)
{
	struct termios t;
	return tcgetattr(fd, &t) == 0;
}

void ui_size(int fd, int *cols, int *rows)
{
	struct winsize ws;
	if (ioctl(fd, TIOCGWINSZ, &ws) != 0) {
		*cols = *rows = 0;
		return;
	}
	*cols = ws.ws_col;
	*rows = ws.ws_row;
}
