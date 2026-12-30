/* scan-engine-android
   Copyright (C) 2026 Petar Popov

   The Engine's log: the messages of the Engine, its backends and the
   sanei modules, on their way to the app.

   This program is free software; you can redistribute it and/or
   modify it under the terms of the GNU General Public License as
   published by the Free Software Foundation; either version 2 of the
   License, or (at your option) any later version.

   This program is distributed in the hope that it will be useful, but
   WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
   General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program.  If not, see <https://www.gnu.org/licenses/>.

   As a special exception, the authors of SANE give permission for
   additional uses of the libraries contained in this release of SANE.

   The exception is that, if you link a SANE library with other files
   to produce an executable, this does not by itself cause the
   resulting executable to be covered by the GNU General Public
   License.  Your use of that executable is in no way restricted on
   account of linking the SANE library code into it.

   This exception does not, however, invalidate any other reasons why
   the executable file might be covered by the GNU General Public
   License.

   If you submit changes to SANE to the maintainers to be included in
   a subsequent release, you agree by submitting the changes that
   those changes may be distributed with this exception intact.

   If you write modifications of your own for SANE, it is your choice
   whether to permit this exception to apply to your modifications.
   If you do not wish that, delete this exception notice.  */

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "engine.h"

/* Only for the declaration of sanei_debug_log.  */
#define BACKEND_NAME engine_log
#define DEBUG_DECLARE_ONLY
#include "sane/sanei_debug.h"

/* The app's pipe, or -1 before engine_log_to.  Once open, this number stays
   open, so a thread that logs never writes to a descriptor closed under it.
   There is no lock, which a signal handler that logs, as hp's does, could
   wait on for ever.  */
static atomic_int log_fd = -1;

void
engine_log_to (int fd)
{
  int current = -1;
  fcntl (fd, F_SETFL, fcntl (fd, F_GETFL) | O_NONBLOCK);
  if (!atomic_compare_exchange_strong (&log_fd, &current, fd))
    {
      dup2 (fd, current);
      close (fd);
    }
}

/* What sanei_debug.h makes of every DBG.  One write per line: a pipe takes a
   write of this size whole or not at all, whichever thread it comes from.  */
void
sanei_debug_log (int level, const char *be, const char *fmt, va_list ap)
{
  char line[ENGINE_LOG_LINE_SIZE];
  int fd = atomic_load (&log_fd);
  int saved_errno = errno;
  size_t start, length, i;

  if (level > ENGINE_LOG_LEVEL || fd < 0)
    return;
  snprintf (line, sizeof line, "%s: ", be);
  start = strlen (line);
  vsnprintf (line + start, sizeof line - start, fmt, ap);
  length = strlen (line);
  while (length > start && line[length - 1] == '\n')
    length--;
  if (length > start)
    {
      for (i = start; i < length; i++)
        if (line[i] == '\n')
          line[i] = ' ';
      /* In place of the string's end.  */
      line[length++] = '\n';
      if (write (fd, line, length) < 0)
        {
          /* The pipe is full, or the app is gone: the line is lost.  */
        }
    }
  errno = saved_errno;
}
