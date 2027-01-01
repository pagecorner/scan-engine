/* scan-engine
   Copyright (C) 2026 Petar Popov

   Host test of the Engine core.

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

/* Host test of the Engine core: scans with the SANE test backend through
   an Engine handle and engine_stream_page into a pipe and reads the Page stream back the way the
   app does.  Run one test by name, or all with no argument.  */

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "engine.h"
#include "sane/saneopts.h"
#include "sane/sanei_config.h"
#include "sane/sanei_thread.h"
#include "sane/sanei_usb.h"
/* Only for the declaration of sanei_debug_log.  */
#define BACKEND_NAME engine_host_test
#define DEBUG_DECLARE_ONLY
#include "sane/sanei_debug.h"

static int failures;

#define CHECK(cond)                                                        \
  do                                                                       \
    {                                                                      \
      if (!(cond))                                                         \
        {                                                                  \
          fprintf (stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, \
                   #cond);                                                 \
          failures++;                                                      \
        }                                                                  \
    }                                                                      \
  while (0)

#define CHECK_EQ(actual, expected)                                         \
  do                                                                       \
    {                                                                      \
      long long a_ = (long long) (actual), e_ = (long long) (expected);    \
      if (a_ != e_)                                                        \
        {                                                                  \
          fprintf (stderr, "%s:%d: %s is %lld, expected %lld\n", __FILE__, \
                   __LINE__, #actual, a_, e_);                             \
          failures++;                                                      \
        }                                                                  \
    }                                                                      \
  while (0)

/* ---- Page stream reader ---------------------------------------------------- */

#define MAX_FRAMES 4

typedef struct
{
  int format, last_frame, bytes_per_line, pixels_per_line, lines, depth;
  long long bytes;
  uint64_t hash; /* FNV-1a over the frame's bytes, in order */
} frame;

typedef struct
{
  int fd;
  long long close_after_bytes; /* < 0: read to the end; 0: close after HEAD */
  frame frames[MAX_FRAMES];
  int frame_count;
  int end_seen;
  int end_status;
  int malformed;
  long long bytes_after_end;
} page_reader;

#define FNV1A_START 0xcbf29ce484222325ULL

static uint64_t
fnv1a (uint64_t hash, unsigned char byte)
{
  return (hash ^ byte) * 0x100000001b3ULL;
}

static int
read_exact (int fd, void *buf, size_t n)
{
  unsigned char *p = buf;
  while (n > 0)
    {
      ssize_t r = read (fd, p, n);
      if (r < 0 && errno == EINTR)
        continue;
      if (r <= 0)
        return 0;
      p += r;
      n -= (size_t) r;
    }
  return 1;
}

static int
read_i32 (int fd, int32_t *v)
{
  unsigned char b[4];
  if (!read_exact (fd, b, 4))
    return 0;
  *v = (int32_t) ((uint32_t) b[0] | (uint32_t) b[1] << 8
                  | (uint32_t) b[2] << 16 | (uint32_t) b[3] << 24);
  return 1;
}

static void *
read_page (void *arg)
{
  page_reader *r = arg;
  static unsigned char buf[64 * 1024];
  long long total = 0;
  char tag[4];

  while (read_exact (r->fd, tag, 4))
    {
      if (r->end_seen)
        {
          r->bytes_after_end += 4;
          continue;
        }
      if (memcmp (tag, ENGINE_RECORD_HEAD, 4) == 0)
        {
          int32_t v[6];
          int i;
          for (i = 0; i < 6; i++)
            if (!read_i32 (r->fd, &v[i]))
              {
                r->malformed = 1;
                return NULL;
              }
          if (r->frame_count == MAX_FRAMES)
            {
              r->malformed = 1;
              return NULL;
            }
          frame *p = &r->frames[r->frame_count++];
          memset (p, 0, sizeof *p);
          p->hash = FNV1A_START;
          p->format = v[0];
          p->last_frame = v[1];
          p->bytes_per_line = v[2];
          p->pixels_per_line = v[3];
          p->lines = v[4];
          p->depth = v[5];
          if (r->close_after_bytes == 0)
            {
              close (r->fd);
              return NULL;
            }
        }
      else if (memcmp (tag, ENGINE_RECORD_DATA, 4) == 0)
        {
          int32_t len;
          if (r->frame_count == 0 || !read_i32 (r->fd, &len) || len <= 0)
            {
              r->malformed = 1;
              return NULL;
            }
          frame *p = &r->frames[r->frame_count - 1];
          while (len > 0)
            {
              size_t n = (size_t) len < sizeof buf ? (size_t) len : sizeof buf;
              size_t i;
              if (!read_exact (r->fd, buf, n))
                {
                  r->malformed = 1;
                  return NULL;
                }
              for (i = 0; i < n; i++)
                p->hash = fnv1a (p->hash, buf[i]);
              p->bytes += (long long) n;
              total += (long long) n;
              len -= (int32_t) n;
            }
          if (r->close_after_bytes >= 0 && total >= r->close_after_bytes)
            {
              close (r->fd);
              return NULL;
            }
        }
      else if (memcmp (tag, ENGINE_RECORD_END, 4) == 0)
        {
          int32_t status;
          if (!read_i32 (r->fd, &status))
            {
              r->malformed = 1;
              return NULL;
            }
          r->end_seen = 1;
          r->end_status = status;
        }
      else
        {
          r->malformed = 1;
          return NULL;
        }
    }
  close (r->fd);
  return NULL;
}

/* ---- test backend handle --------------------------------------------------- */

/* The Engine's handle on the test backend's device 0, and the backend and
   SANE handle under it for direct calls.  */
static engine_handle *engine;
static const engine_backend *backend;
static SANE_Handle handle;

static void
open_test_scanner (void)
{
  if (engine_open ("test", "0", &engine) != SANE_STATUS_GOOD)
    {
      fprintf (stderr, "cannot open the test backend's device 0\n");
      exit (1);
    }
  backend = engine->backend;
  handle = engine->sane;
}

static void
close_test_scanner (void)
{
  backend->cancel (handle);
  engine_close (engine);
}

static int
find_option (const char *name)
{
  SANE_Int count = 0, i;
  backend->control_option (handle, 0, SANE_ACTION_GET_VALUE, &count, NULL);
  for (i = 1; i < count; i++)
    {
      const SANE_Option_Descriptor *d =
        backend->get_option_descriptor (handle, i);
      if (d && d->name && strcmp (d->name, name) == 0)
        return i;
    }
  fprintf (stderr, "test backend has no option %s\n", name);
  exit (1);
}

static void
set_string (const char *name, const char *value)
{
  char buf[256];
  snprintf (buf, sizeof buf, "%s", value);
  CHECK_EQ (backend->control_option (handle, find_option (name),
                                     SANE_ACTION_SET_VALUE, buf, NULL),
            SANE_STATUS_GOOD);
}

static void
set_number (const char *name, double value)
{
  int option = find_option (name);
  const SANE_Option_Descriptor *d =
    backend->get_option_descriptor (handle, option);
  SANE_Word w = d->type == SANE_TYPE_FIXED ? SANE_FIX (value)
                                           : (SANE_Word) value;
  CHECK_EQ (backend->control_option (handle, option, SANE_ACTION_SET_VALUE,
                                     &w, NULL),
            SANE_STATUS_GOOD);
}

static void
set_bool (const char *name, SANE_Bool value)
{
  CHECK_EQ (backend->control_option (handle, find_option (name),
                                     SANE_ACTION_SET_VALUE, &value, NULL),
            SANE_STATUS_GOOD);
}

/* A 10 mm square at 254 dpi: 100 x 100 pixels.  The test backend rounds
   geometry to whole millimetres.  */
static void
set_100_pixel_square (void)
{
  set_number (SANE_NAME_SCAN_RESOLUTION, 254);
  set_number (SANE_NAME_SCAN_TL_X, 0);
  set_number (SANE_NAME_SCAN_TL_Y, 0);
  set_number (SANE_NAME_SCAN_BR_X, 10);
  set_number (SANE_NAME_SCAN_BR_Y, 10);
}

/* Streams one Page into a pipe while a reader thread consumes it.  */
static SANE_Status
stream_page (page_reader *reader, long long close_after_bytes)
{
  int fds[2];
  pthread_t thread;
  SANE_Status status;

  memset (reader, 0, sizeof *reader);
  reader->close_after_bytes = close_after_bytes;
  if (pipe (fds) != 0)
    {
      perror ("pipe");
      exit (1);
    }
  reader->fd = fds[0];
  pthread_create (&thread, NULL, read_page, reader);
  status = engine_stream_page (engine, fds[1]);
  close (fds[1]);
  pthread_join (thread, NULL);
  return status;
}

/* Reads one frame straight from the backend, without the Engine, and
   hashes it the way the Page reader does.  */
static uint64_t
direct_frame_hash (void)
{
  static SANE_Byte buf[64 * 1024];
  uint64_t hash = FNV1A_START;
  SANE_Int length, i;
  SANE_Status status = backend->start (handle);
  while (status == SANE_STATUS_GOOD)
    {
      status = backend->read (handle, buf, sizeof buf, &length);
      if (status == SANE_STATUS_GOOD)
        for (i = 0; i < length; i++)
          hash = fnv1a (hash, buf[i]);
    }
  CHECK_EQ (status, SANE_STATUS_EOF);
  backend->cancel (handle);
  return hash;
}

/* ---- tests ------------------------------------------------------------------ */

static void
gray_page_is_one_header_its_rows_and_a_good_end (void)
{
  page_reader r;
  open_test_scanner ();
  set_string (SANE_NAME_SCAN_MODE, SANE_VALUE_SCAN_MODE_GRAY);
  set_number (SANE_NAME_BIT_DEPTH, 8);
  set_100_pixel_square ();

  CHECK_EQ (stream_page (&r, -1), SANE_STATUS_GOOD);

  CHECK (!r.malformed);
  CHECK_EQ (r.frame_count, 1);
  CHECK_EQ (r.frames[0].format, SANE_FRAME_GRAY);
  CHECK_EQ (r.frames[0].last_frame, 1);
  CHECK_EQ (r.frames[0].pixels_per_line, 100);
  CHECK_EQ (r.frames[0].bytes_per_line, 100);
  CHECK_EQ (r.frames[0].lines, 100);
  CHECK_EQ (r.frames[0].depth, 8);
  CHECK_EQ (r.frames[0].bytes, 100 * 100);
  CHECK (r.end_seen);
  CHECK_EQ (r.end_status, SANE_STATUS_GOOD);
  CHECK_EQ (r.bytes_after_end, 0);
  close_test_scanner ();
}

static void
colour_16_bit_rows_pass_through_unchanged (void)
{
  page_reader r;
  uint64_t expected;
  open_test_scanner ();
  set_string (SANE_NAME_SCAN_MODE, SANE_VALUE_SCAN_MODE_COLOR);
  set_number (SANE_NAME_BIT_DEPTH, 16);
  set_string ("test-picture", "Color pattern");
  set_100_pixel_square ();
  expected = direct_frame_hash ();

  CHECK_EQ (stream_page (&r, -1), SANE_STATUS_GOOD);

  CHECK (!r.malformed);
  CHECK_EQ (r.frame_count, 1);
  CHECK_EQ (r.frames[0].format, SANE_FRAME_RGB);
  CHECK_EQ (r.frames[0].depth, 16);
  CHECK_EQ (r.frames[0].bytes_per_line, 100 * 3 * 2);
  CHECK_EQ (r.frames[0].bytes, 100 * 100 * 3 * 2);
  CHECK (r.frames[0].hash == expected);
  CHECK_EQ (r.end_status, SANE_STATUS_GOOD);
  close_test_scanner ();
}

static void
three_pass_page_has_a_header_per_colour_frame (void)
{
  page_reader r;
  int i;
  open_test_scanner ();
  set_string (SANE_NAME_SCAN_MODE, SANE_VALUE_SCAN_MODE_COLOR);
  set_number (SANE_NAME_BIT_DEPTH, 8);
  set_bool ("three-pass", SANE_TRUE);
  set_100_pixel_square ();

  CHECK_EQ (stream_page (&r, -1), SANE_STATUS_GOOD);

  CHECK (!r.malformed);
  CHECK_EQ (r.frame_count, 3);
  CHECK_EQ (r.frames[0].format, SANE_FRAME_RED);
  CHECK_EQ (r.frames[1].format, SANE_FRAME_GREEN);
  CHECK_EQ (r.frames[2].format, SANE_FRAME_BLUE);
  CHECK_EQ (r.frames[0].last_frame, 0);
  CHECK_EQ (r.frames[1].last_frame, 0);
  CHECK_EQ (r.frames[2].last_frame, 1);
  for (i = 0; i < 3; i++)
    CHECK_EQ (r.frames[i].bytes, 100 * 100);
  CHECK (r.end_seen);
  CHECK_EQ (r.end_status, SANE_STATUS_GOOD);
  close_test_scanner ();
}

static void
page_of_unknown_height_still_ends_cleanly (void)
{
  page_reader r;
  open_test_scanner ();
  set_string (SANE_NAME_SCAN_MODE, SANE_VALUE_SCAN_MODE_GRAY);
  set_number (SANE_NAME_BIT_DEPTH, 8);
  set_100_pixel_square ();
  set_bool ("hand-scanner", SANE_TRUE);

  CHECK_EQ (stream_page (&r, -1), SANE_STATUS_GOOD);

  CHECK (!r.malformed);
  CHECK_EQ (r.frame_count, 1);
  CHECK_EQ (r.frames[0].lines, -1);
  CHECK (r.frames[0].bytes > 0);
  CHECK_EQ (r.frames[0].bytes % r.frames[0].bytes_per_line, 0);
  CHECK (r.end_seen);
  CHECK_EQ (r.end_status, SANE_STATUS_GOOD);
  close_test_scanner ();
}

static void
backend_error_ends_the_page_with_its_status (void)
{
  page_reader r;
  open_test_scanner ();
  set_100_pixel_square ();
  set_string ("read-return-value", "SANE_STATUS_JAMMED");

  CHECK_EQ (stream_page (&r, -1), SANE_STATUS_JAMMED);

  CHECK (!r.malformed);
  CHECK (r.end_seen);
  CHECK_EQ (r.end_status, SANE_STATUS_JAMMED);

  /* The failed Page leaves the scanner ready for the next one.  */
  set_string ("read-return-value", "Default");
  CHECK_EQ (stream_page (&r, -1), SANE_STATUS_GOOD);
  CHECK_EQ (r.frames[0].bytes, 100 * 100);
  close_test_scanner ();
}

/* After a backend error the Engine cancels the Page at once, while the
   backend's reader thread may still be starting.  A cancel in that window
   used to hang in about 1 newly started process in 10, and far less often
   later in a process, so this runs the backend error test 300 times, each in
   a newly executed copy of this program that SIGALRM ends if it hangs.  */
static void
backend_error_right_after_start_never_hangs (void)
{
  int i, wstatus = 0;
  fflush (NULL);
  for (i = 0; i < 300; i++)
    {
      pid_t child = fork ();
      if (child == 0)
        {
          int null = open ("/dev/null", O_WRONLY);
          dup2 (null, STDOUT_FILENO);
          alarm (2);
          execl ("/proc/self/exe", "engine_host_test",
                 "backend_error_ends_the_page_with_its_status", (char *) NULL);
          _exit (127);
        }
      if (child < 0 || waitpid (child, &wstatus, 0) != child
          || !WIFEXITED (wstatus) || WEXITSTATUS (wstatus) != 0)
        break;
    }
  CHECK (!WIFSIGNALED (wstatus));
  CHECK_EQ (i, 300);
}

static void
app_closing_the_pipe_cancels_the_page (void)
{
  page_reader r;
  open_test_scanner ();
  set_string (SANE_NAME_SCAN_MODE, SANE_VALUE_SCAN_MODE_COLOR);
  set_number (SANE_NAME_BIT_DEPTH, 8);
  /* 2000 x 2000 pixels, 12 MB: far more than a pipe buffers.  */
  set_number (SANE_NAME_SCAN_RESOLUTION, 254);
  set_number (SANE_NAME_SCAN_BR_X, 200);
  set_number (SANE_NAME_SCAN_BR_Y, 200);

  CHECK_EQ (stream_page (&r, 1), SANE_STATUS_IO_ERROR);
  CHECK (!r.end_seen);

  /* The Engine survives and the scanner takes the next Page.  */
  set_100_pixel_square ();
  CHECK_EQ (stream_page (&r, -1), SANE_STATUS_GOOD);
  CHECK_EQ (r.end_status, SANE_STATUS_GOOD);
  close_test_scanner ();
}

static double
seconds_since (const struct timespec *start)
{
  struct timespec now;
  clock_gettime (CLOCK_MONOTONIC, &now);
  return (double) (now.tv_sec - start->tv_sec)
         + (double) (now.tv_nsec - start->tv_nsec) / 1e9;
}

static void *
cancel_after_half_a_second (void *arg)
{
  usleep (500 * 1000);
  engine_cancel (arg);
  return NULL;
}

/* The app cancels through its own binder call, on another thread than the
   one streaming the Page.  */
static void
cancel_from_another_thread_ends_the_page_promptly (void)
{
  page_reader r;
  pthread_t canceller;
  struct timespec start;
  open_test_scanner ();
  set_string (SANE_NAME_SCAN_MODE, SANE_VALUE_SCAN_MODE_COLOR);
  set_number (SANE_NAME_BIT_DEPTH, 8);
  /* 1000 x 1000 pixels of colour in 64 KB writes 200 ms apart: about 9 s.  */
  set_number (SANE_NAME_SCAN_RESOLUTION, 127);
  set_number (SANE_NAME_SCAN_BR_X, 200);
  set_number (SANE_NAME_SCAN_BR_Y, 200);
  set_bool ("read-delay", SANE_TRUE);
  set_number ("read-delay-duration", 200000);

  clock_gettime (CLOCK_MONOTONIC, &start);
  pthread_create (&canceller, NULL, cancel_after_half_a_second, engine);
  CHECK_EQ (stream_page (&r, -1), SANE_STATUS_CANCELLED);
  pthread_join (canceller, NULL);

  CHECK (seconds_since (&start) < 2);
  CHECK (!r.malformed);
  CHECK_EQ (r.frame_count, 1);
  CHECK (r.frames[0].bytes > 0);
  CHECK (r.end_seen);
  CHECK_EQ (r.end_status, SANE_STATUS_CANCELLED);

  /* The cancelled Scan Job scans no further Page.  */
  CHECK_EQ (stream_page (&r, -1), SANE_STATUS_CANCELLED);
  CHECK_EQ (r.frame_count, 0);
  CHECK_EQ (r.end_status, SANE_STATUS_CANCELLED);
  close_test_scanner ();

  /* The device is free for the next Scan Job.  The test backend keeps its
     option values across close and open.  */
  open_test_scanner ();
  set_bool ("read-delay", SANE_FALSE);
  set_100_pixel_square ();
  CHECK_EQ (stream_page (&r, -1), SANE_STATUS_GOOD);
  CHECK_EQ (r.frames[0].bytes, 100 * 100 * 3);
  close_test_scanner ();
}

static int
sigpipe_is_ignored (void)
{
  struct sigaction act;
  return sigaction (SIGPIPE, NULL, &act) == 0 && act.sa_handler == SIG_IGN;
}

/* The Engine ignores SIGPIPE once for the whole process; a backend joining
   its reader thread must not undo that.  */
static void
sigpipe_stays_ignored_after_every_kind_of_page_end (void)
{
  page_reader r;
  open_test_scanner ();
  set_100_pixel_square ();

  CHECK_EQ (stream_page (&r, -1), SANE_STATUS_GOOD);
  CHECK (sigpipe_is_ignored ());

  set_string ("read-return-value", "SANE_STATUS_JAMMED");
  CHECK_EQ (stream_page (&r, -1), SANE_STATUS_JAMMED);
  CHECK (sigpipe_is_ignored ());
  set_string ("read-return-value", "Default");

  /* 2000 x 2000 pixels: the app closes the pipe while the reader runs.  */
  set_number (SANE_NAME_SCAN_BR_X, 200);
  set_number (SANE_NAME_SCAN_BR_Y, 200);
  CHECK_EQ (stream_page (&r, 1), SANE_STATUS_IO_ERROR);
  CHECK (sigpipe_is_ignored ());

  /* A Scan Job cancelled in the middle of a Page, while the reader runs.  */
  {
    static SANE_Byte buf[1024];
    SANE_Int length;
    CHECK_EQ (backend->start (handle), SANE_STATUS_GOOD);
    CHECK_EQ (backend->read (handle, buf, sizeof buf, &length),
              SANE_STATUS_GOOD);
    backend->cancel (handle);
    CHECK (sigpipe_is_ignored ());
  }
  close_test_scanner ();
}

static int
pixma_style_reader (void *stop)
{
  while (!*(volatile SANE_Bool *) stop)
    usleep (1000);
  return SANE_STATUS_GOOD;
}

/* pixma starts its reader with sanei_thread_begin, stops it with a flag and
   joins it with sanei_thread_waitpid.  No scanner is needed for that path.  */
static void
sigpipe_stays_ignored_after_a_pixma_style_reader_is_joined (void)
{
  SANE_Bool stop = SANE_FALSE;
  SANE_Pid pid;
  int status = -1;

  sanei_thread_init ();
  pid = sanei_thread_begin (pixma_style_reader, &stop);
  CHECK (sanei_thread_is_valid (pid));
  stop = SANE_TRUE;
  CHECK (sanei_thread_is_valid (sanei_thread_waitpid (pid, &status)));
  CHECK_EQ (status, SANE_STATUS_GOOD);
  CHECK (sigpipe_is_ignored ());
}

/* The backend joins its reader when it hands over the last rows, before the
   Engine writes them and END.  An app that closes the pipe then must give a
   write error on any Page, not only the first.  The run is in a child
   process, so a SIGPIPE death shows as a failure instead of ending the
   test program.  */
static void
app_closing_the_pipe_on_a_later_page_is_a_write_error (void)
{
  int wstatus = 0;
  pid_t child;
  fflush (NULL);
  child = fork ();
  if (child == 0)
    {
      page_reader r;
      open_test_scanner ();
      set_100_pixel_square ();
      CHECK_EQ (stream_page (&r, -1), SANE_STATUS_GOOD);

      /* The reader holds back the rows for 200 ms, so the app has closed
         the pipe after HEAD before the Engine writes them.  */
      set_bool ("read-delay", SANE_TRUE);
      set_number ("read-delay-duration", 200000);
      CHECK_EQ (stream_page (&r, 0), SANE_STATUS_IO_ERROR);
      CHECK (!r.end_seen);
      close_test_scanner ();
      _exit (failures ? 1 : 0);
    }
  CHECK (child > 0 && waitpid (child, &wstatus, 0) == child);
  if (WIFSIGNALED (wstatus))
    fprintf (stderr, "the Engine died of signal %d\n", WTERMSIG (wstatus));
  CHECK (WIFEXITED (wstatus) && WEXITSTATUS (wstatus) == 0);
}

static long
max_rss_kb (void)
{
  struct rusage usage;
  getrusage (RUSAGE_SELF, &usage);
  return usage.ru_maxrss;
}

static void
large_page_streams_in_bounded_memory (void)
{
  page_reader r;
  long before;
  open_test_scanner ();
  set_string (SANE_NAME_SCAN_MODE, SANE_VALUE_SCAN_MODE_COLOR);
  set_number (SANE_NAME_BIT_DEPTH, 16);
  /* 4724 x 4724 pixels of 16-bit colour: 134 MB.  */
  set_number (SANE_NAME_SCAN_RESOLUTION, 600);
  set_number (SANE_NAME_SCAN_BR_X, 200);
  set_number (SANE_NAME_SCAN_BR_Y, 200);
  before = max_rss_kb ();

  CHECK_EQ (stream_page (&r, -1), SANE_STATUS_GOOD);

  CHECK_EQ (r.frames[0].bytes, 4724LL * 4724 * 3 * 2);
  CHECK_EQ (r.end_status, SANE_STATUS_GOOD);
  /* Neither the Engine nor the backend held the Page.  */
  CHECK (max_rss_kb () - before < 16 * 1024);
  close_test_scanner ();
}

static void
linked_backends_are_found_by_name (void)
{
  const engine_backend *pixma = engine_find_backend ("pixma");
  const SANE_Device **devices;
  SANE_Int version;

  CHECK (engine_find_backend ("test") != NULL);
  CHECK (engine_find_backend ("genesys") == NULL);
  CHECK (pixma != NULL);
  if (!pixma)
    return;

  /* pixma runs through its own entry points: no device is attached here.  */
  CHECK_EQ (pixma->init (&version, NULL), SANE_STATUS_GOOD);
  CHECK_EQ (pixma->get_devices (&devices, SANE_TRUE), SANE_STATUS_GOOD);
  CHECK (devices != NULL && devices[0] == NULL);
  pixma->exit ();
}

/* The release-1 set: pixma and the untested USB backends whose every
   compiled file carries the SANE exception and that need no firmware
   file.  */
static const char *const release_backends[] = {
  "pixma", "avision", "plustek", "fujitsu", "canon_dr", "hp", "hp3900",
  "hp5400", "hp5590", "hpljm1005", "lexmark", "rts8891", "umax1220u",
};

static void
release_backends_initialise_and_list_no_device (void)
{
  size_t i;

  CHECK (engine_find_backend ("epjitsu") == NULL);
  CHECK (engine_find_backend ("epson") == NULL);
  CHECK (engine_find_backend ("canon630u") == NULL);
  for (i = 0; i < sizeof release_backends / sizeof release_backends[0]; i++)
    {
      const engine_backend *backend = engine_find_backend (release_backends[i]);
      const SANE_Device **devices = NULL;
      SANE_Int version;

      if (!backend)
        {
          fprintf (stderr, "backend %s is not linked\n", release_backends[i]);
          failures++;
          continue;
        }
      CHECK_EQ (backend->init (&version, NULL), SANE_STATUS_GOOD);
      CHECK_EQ (backend->get_devices (&devices, SANE_TRUE), SANE_STATUS_GOOD);
      CHECK (devices != NULL && devices[0] == NULL);
      backend->exit ();
    }
}

/* Reads the conf sanei_config_open serves for name; 0 when it serves none.  */
static int
read_conf (const char *name, char *text, size_t size)
{
  FILE *fp = sanei_config_open (name);
  size_t n;

  if (!fp)
    return 0;
  n = fread (text, 1, size - 1, fp);
  text[n] = '\0';
  fclose (fp);
  return 1;
}

static void
linked_backends_read_their_upstream_conf (void)
{
  char text[16384];

  /* fujitsu finds a USB device only through the usb lines of its conf.  */
  CHECK (read_conf ("fujitsu.conf", text, sizeof text));
  CHECK (strstr (text, "\nusb 0x04c5 0x1042\n") != NULL);
  CHECK (read_conf ("lexmark.conf", text, sizeof text));
  CHECK (strstr (text, "usb 0x043d 0x007c") != NULL);
  /* No conf for a backend that is not linked.  */
  CHECK (!read_conf ("genesys.conf", text, sizeof text));
  CHECK (!read_conf ("epjitsu.conf", text, sizeof text));
}

/* ---- USB file descriptors -------------------------------------------------- */

/* A pipe stands in for a USB device's file descriptor: the Engine is given
   its write end, and the read end sees the end of the pipe once the Engine
   has closed it.  The test backend lists its devices whatever the fd.  */
typedef struct
{
  int fd;   /* given to the Engine */
  int seen; /* kept by the test */
} usb_stand_in;

static usb_stand_in
new_usb_stand_in (void)
{
  int fds[2];
  usb_stand_in usb;
  if (pipe (fds) != 0)
    {
      perror ("pipe");
      exit (1);
    }
  fcntl (fds[0], F_SETFL, O_NONBLOCK);
  usb.seen = fds[0];
  usb.fd = fds[1];
  return usb;
}

/* Whether the Engine has closed the fd: no write end is left open.  */
static int
usb_closed (usb_stand_in usb)
{
  char byte;
  return read (usb.seen, &byte, 1) == 0;
}

static void
usb_fd_stays_open_until_its_handle_closes (void)
{
  usb_stand_in usb = new_usb_stand_in ();
  engine_handle *h = NULL;

  CHECK_EQ (engine_open_usb ("test", usb.fd, &h), SANE_STATUS_GOOD);
  CHECK (!usb_closed (usb));
  if (h)
    engine_close (h);
  CHECK (usb_closed (usb));
  close (usb.seen);
}

static void
usb_fd_is_closed_when_no_device_opens (void)
{
  usb_stand_in unknown = new_usb_stand_in ();
  usb_stand_in no_device = new_usb_stand_in ();
  engine_handle *h = NULL;

  CHECK_EQ (engine_open_usb ("genesys", unknown.fd, &h), SANE_STATUS_INVAL);
  CHECK (usb_closed (unknown));
  /* pixma finds no device behind a pipe.  */
  CHECK_EQ (engine_open_usb ("pixma", no_device.fd, &h), SANE_STATUS_INVAL);
  CHECK (usb_closed (no_device));
  close (unknown.seen);
  close (no_device.seen);
}

/* The scanner at the USB port, for the tests that attach one.  The linker sends
   the linked code's calls of these functions here (--wrap in CMakeLists.txt).
   As sanei_usb does on Android, the stub names the scanner after the number of
   its file descriptor, finds it only in a scan after it was given that, and
   opens it by no other name.  The name is sanei_usb's: see store_name.  */
static struct
{
  int attached;
  const char *node; /* what stands in for its device node */
  SANE_Word vendor, product;
  int answers;     /* control messages, with zeros */
  int is_hp5590;   /* answers them as a scanner of hp5590 */
  int sheets;      /* in the feeder of that one */
  int says_empty;  /* it has sent all its rows, it says */
  long long sent;  /* bytes of its sheets, one after another */
  int speaks_scl;  /* answers inquiries */
  int model;       /* the number by which hp asks for its model */
  int unknown;     /* the number of a setting or of data that it does not
                      know; -1 for none */
  int error;       /* it has one to tell */
  char asked[11000]; /* whether it was asked for the setting or data of a
                        number; hp's highest is 10970 */
  int transfers;   /* so far, when it speaks SCL */
  int silent_from; /* the first of them that fails; 0 for none */
  int silent_to;   /* the last one */
  int failed;      /* so many have */
  int empty_from;  /* the first transfer from which on its answers are empty;
                      0 for none */
  int is_late;     /* each answer comes only with the second read of it, and the
                      first one is empty */
  int reads;       /* of the answer to the last inquiry */
  int most_reads;  /* of one answer */
  int waits;       /* reads for which there was no answer: each takes as long
                      as a transfer may */
  int users;       /* of sanei_usb: without any it finds no device */
  const char *name; /* empty while the Engine has no descriptor for it */
  int found;       /* by a scan */
  int is_open;
  int opens;       /* so far */
  int most_opens;  /* that succeed; 0 for no limit */
  int strays;      /* opens by another name, while it has one */
  char answer[128]; /* to the last inquiry */
  size_t answer_length;
} port;

/* No device of sanei_usb's own: those of its functions that are not replaced
   here refuse it.  */
#define SCANNER_DN 1000

static void
attach_scanner (SANE_Word vendor, SANE_Word product)
{
  memset (&port, 0, sizeof port);
  port.attached = 1;
  port.node = "/dev/null";
  port.vendor = vendor;
  port.product = product;
  port.unknown = -1;
  port.name = "";
}

/* sanei_usb frees the name of a device when it stores one of another name.
   Here such a name is cleared, and its memory is not used again soon: a backend
   that has kept no copy of it then always fails.  */
static const char *
store_name (int fd)
{
  static char names[8][40];
  static int stored;
  char name[sizeof names[0]];

  snprintf (name, sizeof name, "libusb:android:%d", fd);
  if (strcmp (names[stored], name) != 0)
    {
      names[stored][0] = '\0';
      stored = (stored + 1) % (int) (sizeof names / sizeof names[0]);
      strcpy (names[stored], name);
    }
  return names[stored];
}

/* The backends wait between transfers; no stub needs that.  */
int __real_usleep (useconds_t);
int
__wrap_usleep (useconds_t time)
{
  return port.attached ? 0 : __real_usleep (time);
}

void __real_sanei_usb_set_android_fd (int);
void
__wrap_sanei_usb_set_android_fd (int fd)
{
  if (!port.attached)
    {
      __real_sanei_usb_set_android_fd (fd);
      return;
    }
  port.name = fd >= 0 ? store_name (fd) : "";
  port.found = port.is_open = 0;
}

void __real_sanei_usb_scan_devices (void);
void
__wrap_sanei_usb_scan_devices (void)
{
  if (!port.attached)
    __real_sanei_usb_scan_devices ();
  else
    port.found = port.users > 0 && port.name[0];
}

void __real_sanei_usb_init (void);
void
__wrap_sanei_usb_init (void)
{
  if (!port.attached)
    {
      __real_sanei_usb_init ();
      return;
    }
  port.users++;
  __wrap_sanei_usb_scan_devices ();
}

void __real_sanei_usb_exit (void);
void
__wrap_sanei_usb_exit (void)
{
  if (!port.attached)
    __real_sanei_usb_exit ();
  else if (port.users > 0 && --port.users == 0)
    port.found = port.is_open = 0;
}

SANE_Status __real_sanei_usb_find_devices (SANE_Int, SANE_Int,
                                           SANE_Status (*) (SANE_String_Const));
SANE_Status
__wrap_sanei_usb_find_devices (SANE_Int vendor, SANE_Int product,
                               SANE_Status (*attach) (SANE_String_Const))
{
  if (!port.attached)
    return __real_sanei_usb_find_devices (vendor, product, attach);
  if (vendor == port.vendor && product == port.product && port.found)
    attach (port.name);
  return SANE_STATUS_GOOD;
}

/* LINE is one of a conf: "usb <vendor> <product>".  */
void __real_sanei_usb_attach_matching_devices (const char *,
                                               SANE_Status (*) (const char *));
void
__wrap_sanei_usb_attach_matching_devices (const char *line,
                                          SANE_Status (*attach) (const char *))
{
  int vendor, product;

  if (!port.attached)
    __real_sanei_usb_attach_matching_devices (line, attach);
  else if (sscanf (line, " usb %i %i", &vendor, &product) == 2)
    __wrap_sanei_usb_find_devices (vendor, product, attach);
}

SANE_Status __real_sanei_usb_open (SANE_String_Const, SANE_Int *);
SANE_Status
__wrap_sanei_usb_open (SANE_String_Const name, SANE_Int *dn)
{
  if (!port.attached)
    return __real_sanei_usb_open (name, dn);
  if (!port.found || port.is_open)
    return SANE_STATUS_INVAL;
  if (strcmp (name, port.name) != 0)
    {
      port.strays++;
      return SANE_STATUS_INVAL;
    }
  if (++port.opens > port.most_opens && port.most_opens > 0)
    return SANE_STATUS_IO_ERROR;
  port.is_open = 1;
  *dn = SCANNER_DN;
  return SANE_STATUS_GOOD;
}

/* Tells its ids when KNOWN: sanei_usb refuses a device it does not have.  */
static SANE_Status
tell_ids (int known, SANE_Word *vendor, SANE_Word *product)
{
  if (!known)
    return SANE_STATUS_INVAL;
  *vendor = port.vendor;
  *product = port.product;
  return SANE_STATUS_GOOD;
}

SANE_Status __real_sanei_usb_get_vendor_product (SANE_Int, SANE_Word *,
                                                 SANE_Word *);
SANE_Status
__wrap_sanei_usb_get_vendor_product (SANE_Int dn, SANE_Word *vendor,
                                     SANE_Word *product)
{
  return port.attached
           ? tell_ids (port.found && dn == SCANNER_DN, vendor, product)
           : __real_sanei_usb_get_vendor_product (dn, vendor, product);
}

SANE_Status __real_sanei_usb_get_vendor_product_byname (SANE_String_Const,
                                                        SANE_Word *,
                                                        SANE_Word *);
SANE_Status
__wrap_sanei_usb_get_vendor_product_byname (SANE_String_Const name,
                                            SANE_Word *vendor,
                                            SANE_Word *product)
{
  return port.attached
           ? tell_ids (port.found && strcmp (name, port.name) == 0, vendor,
                       product)
           : __real_sanei_usb_get_vendor_product_byname (name, vendor,
                                                         product);
}

/* An SCL inquiry is "<escape>*s<number><letter>".  The answer repeats that with
   another letter and goes on with a number, with data after their length, or
   with N for what the scanner does not know.  This one is of one of the models
   that hp asks for.  All its settings have the same lowest, highest and present
   value.  Before it is sent data, it is told their number
   ("<escape>*a<number>D"), and has an error when it does not know that.  */
enum
{
  SCL_DITHER_DATA = 0, SCL_MATRIX_DATA = 2, /* else the 10-bit matrix */
  SCL_MODEL_4100C = 16, SCL_MODEL_63X0C = 32, SCL_ADF = 24, SCL_ERRORS = 257,
};

static void
answer_inquiry (int number, char letter)
{
  int data = number == SCL_DITHER_DATA ? 64 : number == SCL_MATRIX_DATA ? 9 : 18;
  char *end = port.answer
              + sprintf (port.answer, "\033*s%d%c", number,
                         letter == 'R' ? 'p' : tolower (letter - 1));

  port.asked[number] = 1;
  if (number == port.unknown)
    end += sprintf (end, "N");
  else if (letter == 'U')
    {
      end += sprintf (end, "%dW", data);
      memset (end, 1, (size_t) data);
      end += data;
    }
  else if (number == port.model)
    end += sprintf (end, number == SCL_MODEL_4100C ? "5W6290A" : "5W6300A");
  else if (number == SCL_ADF)
    end += sprintf (end, "1V");
  else if (number < SCL_ERRORS)
    end += sprintf (end, "N");
  else if (number == SCL_ERRORS)
    end += sprintf (end, "%dV", port.error);
  else
    end += sprintf (end, "%dV",
                    letter == 'L' ? 0 : letter == 'H' ? 2000 : 100);
  port.answer_length = (size_t) (end - port.answer);
  port.reads = 0;
}

/* Counts the next transfer of a scanner that speaks SCL, and says whether it
   fails.  */
static int
next_transfer_fails (void)
{
  int fails = ++port.transfers >= port.silent_from
              && port.transfers <= port.silent_to;
  port.failed += fails;
  return fails;
}

SANE_Status __real_sanei_usb_write_bulk (SANE_Int, const SANE_Byte *,
                                         size_t *);
SANE_Status
__wrap_sanei_usb_write_bulk (SANE_Int dn, const SANE_Byte *data, size_t *size)
{
  const char *inquiry;
  char text[256];
  char letter;
  int number;

  if (!port.attached)
    return __real_sanei_usb_write_bulk (dn, data, size);
  if (port.is_hp5590)
    return SANE_STATUS_GOOD;
  if (!port.speaks_scl || next_transfer_fails ())
    {
      *size = 0;
      return SANE_STATUS_IO_ERROR;
    }
  snprintf (text, sizeof text, "%.*s", (int) *size, (const char *) data);
  inquiry = strstr (text, "\033*s");
  if (inquiry && sscanf (inquiry, "\033*s%d%c", &number, &letter) == 2)
    answer_inquiry (number, letter);
  else if (sscanf (text, "\033*a%d%c", &number, &letter) == 2 && letter == 'D')
    {
      port.asked[number] = 1;
      port.error |= number == port.unknown;
    }
  else if (strstr (text, "\033*oE"))
    port.error = 0;
  return SANE_STATUS_GOOD;
}

/* A scanner of hp5590 has sheets of 148 mm in its feeder, which are white, and
   scans them in lineart at 100 dpi.  It sends 1 for white, and a last byte of 0
   in each row but a sheet's last one.  */
enum { SHEET_ROWS = 583, SHEET_ROW_BYTES = 107 };

static void
send_sheets (SANE_Byte *data, size_t size)
{
  size_t i;

  for (i = 0; i < size; i++, port.sent++)
    {
      long long row = port.sent / SHEET_ROW_BYTES;
      int is_mark = port.sent % SHEET_ROW_BYTES == SHEET_ROW_BYTES - 1;

      data[i] = row >= (long long) port.sheets * SHEET_ROWS ? 0
                : is_mark && row % SHEET_ROWS != SHEET_ROWS - 1 ? 0 : 0xff;
    }
}

/* The answer to an inquiry is lost when its read fails.  */
SANE_Status __real_sanei_usb_read_bulk (SANE_Int, SANE_Byte *, size_t *);
SANE_Status
__wrap_sanei_usb_read_bulk (SANE_Int dn, SANE_Byte *data, size_t *size)
{
  SANE_Status status = SANE_STATUS_GOOD;

  if (!port.attached)
    return __real_sanei_usb_read_bulk (dn, data, size);
  if (port.is_hp5590)
    {
      send_sheets (data, *size);
      return SANE_STATUS_GOOD;
    }
  if (++port.reads > port.most_reads)
    port.most_reads = port.reads;
  if (port.is_late && port.reads == 1)
    {
      *size = 0;
      return SANE_STATUS_EOF;
    }
  port.waits += port.answer_length == 0;
  if (!port.speaks_scl || next_transfer_fails () || !port.answer_length)
    {
      port.answer_length = 0;
      status = SANE_STATUS_IO_ERROR;
    }
  else if (port.empty_from > 0 && port.transfers >= port.empty_from)
    {
      port.answer_length = 0;
      status = SANE_STATUS_EOF;
    }
  if (*size > port.answer_length)
    *size = port.answer_length;
  memcpy (data, port.answer, *size);
  port.answer_length = 0;
  return status;
}

/* hp5590 wraps its commands: it sends a header with the command and the length
   of its data or of the answer, asks whether that was understood, and sends the
   data or reads the answer in pieces.  Afterwards it asks for the last command.
   The scanner says what it is, keeps the count of its scans, gives the answers
   that hp5590 looks for and zeros for the rest.  */
static void
answer_as_hp5590 (SANE_Int type, SANE_Int value, SANE_Int index,
                  SANE_Int length, SANE_Byte *data)
{
  enum
  {
    HEADER = 0x8f, UNDERSTOOD = 0x8e, LAST_COMMAND = 0xc5, INIT = 0x12,
    DATA_STATUS = 0x01, IMAGE_PARAMS = 0x34, MAP = 0x2a, REVERSE_MAP = 0x2b,
    READ_COUNT = 0xf0, WRITE_COUNT = 0xf1,
  };
  static SANE_Byte answer[256], last_command, scan_count[8];
  static size_t told;
  static int to_come; /* bytes of the command's data */

  if (type & 0x80)
    {
      if (value == UNDERSTOOD)
        data[0] = index == 0x20;
      else
        {
          memcpy (data, answer + told, (size_t) length);
          told += (size_t) length;
        }
    }
  else if (value == HEADER && to_come > 0)
    {
      if (last_command == WRITE_COUNT)
        memcpy (scan_count, data, (size_t) length);
      to_come -= length;
    }
  else if (value == HEADER && length == 8)
    {
      memset (answer, 0, sizeof answer);
      told = 0;
      if (data[3] == LAST_COMMAND)
        {
          answer[0] = last_command;
          return;
        }
      last_command = data[3];
      if (!(data[0] & 0x80))
        to_come = data[6] | data[7] << 8;
      if (last_command == INIT)
        /* With a feeder, 2400 dpi, 20400 by 28128 pixels.  */
        memcpy (answer, "\x02SILITEKIPenguin\0\0\0\0\0\0\0\0\0"
                        "0.067\x09\x60\x09\x60\x4f\xb0\x6d\xe0", 38);
      else if (last_command == MAP || last_command == REVERSE_MAP)
        {
          answer[0] = 0x24; /* go on with a bulk transfer */
          to_come = 0;
        }
      else if (last_command == IMAGE_PARAMS)
        answer[0] = 0xc0;
      else if (last_command == READ_COUNT)
        memcpy (answer, scan_count, sizeof scan_count);
      else if (last_command == DATA_STATUS)
        answer[0] = port.says_empty ? 0 : 0x40;
    }
}

SANE_Status __real_sanei_usb_control_msg (SANE_Int, SANE_Int, SANE_Int,
                                          SANE_Int, SANE_Int, SANE_Int,
                                          SANE_Byte *);
SANE_Status
__wrap_sanei_usb_control_msg (SANE_Int dn, SANE_Int type, SANE_Int request,
                              SANE_Int value, SANE_Int index, SANE_Int length,
                              SANE_Byte *data)
{
  if (!port.attached)
    return __real_sanei_usb_control_msg (dn, type, request, value, index,
                                         length, data);
  if (port.is_hp5590)
    {
      answer_as_hp5590 (type, value, index, length, data);
      return SANE_STATUS_GOOD;
    }
  if (!port.answers)
    return SANE_STATUS_IO_ERROR;
  memset (data, 0, (size_t) length);
  return SANE_STATUS_GOOD;
}

void __real_sanei_usb_close (SANE_Int);
void
__wrap_sanei_usb_close (SANE_Int dn)
{
  if (!port.attached)
    __real_sanei_usb_close (dn);
  else if (dn == SCANNER_DN)
    port.is_open = 0;
}

/* No test sends anything to the network: every socket is counted and refused,
   but libusb's netlink one, on which the kernel tells of USB devices.
   pixma_bjnp.c asks for one for each interface except the loopback, so on a
   host without any other this counts none; NoNetworkGuard.cmake does not
   depend on that.  */
static int network_sockets; /* asked for by the linked code */

int __real_socket (int, int, int);
int
__wrap_socket (int domain, int type, int protocol)
{
  if (domain == AF_NETLINK)
    return __real_socket (domain, type, protocol);
  network_sockets++;
  errno = EACCES;
  return -1;
}

/* pixma opens this scanner without a command to it: it only asks for the device
   descriptor, which here names no serial number.  */
static void
opening_a_usb_pixma_asks_for_no_network_socket (void)
{
  usb_stand_in usb = new_usb_stand_in ();
  engine_handle *h = NULL;

  attach_scanner (0x04a9, 0x173a);
  port.answers = 1;
  CHECK_EQ (engine_open_usb ("pixma", usb.fd, &h), SANE_STATUS_GOOD);
  if (h)
    engine_close (h);
  port.attached = 0;
  CHECK_EQ (network_sockets, 0);
  close (usb.seen);
}

static void
usb_open_without_an_fd_is_refused_and_leaves_usb_free (void)
{
  usb_stand_in usb = new_usb_stand_in ();
  engine_handle *h = NULL;

  CHECK_EQ (engine_open_usb ("test", -1, &h), SANE_STATUS_INVAL);
  CHECK_EQ (engine_open_usb ("test", usb.fd, &h), SANE_STATUS_GOOD);
  if (h)
    engine_close (h);
  CHECK (usb_closed (usb));
  close (usb.seen);
}

static void
second_usb_handle_is_busy_until_the_first_closes (void)
{
  usb_stand_in first = new_usb_stand_in ();
  usb_stand_in second = new_usb_stand_in ();
  usb_stand_in third = new_usb_stand_in ();
  engine_handle *h = NULL, *h2 = NULL;

  CHECK_EQ (engine_open_usb ("test", first.fd, &h), SANE_STATUS_GOOD);
  CHECK_EQ (engine_open_usb ("test", second.fd, &h2), SANE_STATUS_DEVICE_BUSY);
  CHECK (usb_closed (second));
  CHECK (!usb_closed (first));
  if (h)
    engine_close (h);

  /* The next Scan Job's fd opens as the first did.  */
  CHECK_EQ (engine_open_usb ("test", third.fd, &h2), SANE_STATUS_GOOD);
  if (h2)
    engine_close (h2);
  CHECK (usb_closed (third));
  close (first.seen);
  close (second.seen);
  close (third.seen);
}

/* A descriptor with this NUMBER, which engine_open_usb closes.  The same device
   node is behind each, so that the scanner has stayed attached, unless the test
   gives it another one.  */
static int
descriptor (int number)
{
  int fd = open (port.node, O_RDWR);

  if (fd < 0 || dup2 (fd, number) != number)
    abort ();
  close (fd);
  return number;
}

/* Every Scan Job of an Engine process brings a new descriptor.  Whether the one
   before could open the scanner or not, and whatever its number was, each
   backend has to look for the scanner again and open it by its new name.  This
   one answers nothing: some backends notice that in sane_open, others would
   only in sane_start.  hp has a second one that answers, because it then keeps
   the scanner's name aside.  rts8891 waits for ever for an answer in sane_open,
   so its scanner can be opened only once, when the backend looks for it.  */
static void
every_release_backend_looks_for_the_scanner_on_each_descriptor (void)
{
  static const struct
  {
    const char *backend;
    SANE_Word vendor, product;
    int speaks_scl, most_opens;
  } scanners[] = {
    { "pixma", 0x04a9, 0x173a, 0, 0 },    { "avision", 0x0638, 0x0a33, 0, 0 },
    { "plustek", 0x04a9, 0x220d, 0, 0 },  { "fujitsu", 0x04c5, 0x1041, 0, 0 },
    { "canon_dr", 0x04a9, 0x1602, 0, 0 }, { "hp", 0x03f0, 0x0101, 0, 0 },
    { "hp", 0x03f0, 0x0101, 1, 0 },       { "hp3900", 0x03f0, 0x2605, 0, 0 },
    { "hp5400", 0x03f0, 0x1005, 0, 0 },   { "hp5590", 0x03f0, 0x1705, 0, 0 },
    { "hpljm1005", 0x03f0, 0x3b17, 0, 0 }, { "lexmark", 0x043d, 0x007c, 0, 0 },
    { "umax1220u", 0x1606, 0x0010, 0, 0 }, { "rts8891", 0x03f0, 0x0705, 0, 1 },
  };
  static const int numbers[] = { 40, 40, 41, 40 };
  size_t i, j;

  CHECK_EQ (sizeof scanners / sizeof scanners[0],
            sizeof release_backends / sizeof release_backends[0]
              + 1 /* hp's second one */);
  for (i = 0; i < sizeof scanners / sizeof scanners[0]; i++)
    {
      attach_scanner (scanners[i].vendor, scanners[i].product);
      port.speaks_scl = scanners[i].speaks_scl;
      port.model = SCL_MODEL_4100C;
      port.most_opens = scanners[i].most_opens;
      for (j = 0; j < sizeof numbers / sizeof numbers[0]; j++)
        {
          engine_handle *h;

          port.opens = port.strays = 0;
          if (engine_open_usb (scanners[i].backend, descriptor (numbers[j]), &h)
              == SANE_STATUS_GOOD)
            engine_close (h);
          if (port.opens == 0 || port.strays > 0)
            {
              fprintf (stderr,
                       "%s, open %d: the scanner is opened %d times, one that "
                       "is gone %d times\n",
                       scanners[i].backend, (int) j + 1, port.opens,
                       port.strays);
              failures++;
            }
        }
    }
  port.attached = 0;
}

/* Two scanners on a hub, which both stay attached: the Engine lets hp5590 keep
   what it knows of its own, while sanei_usb has stored the other one.  */
static void
hp5590_opens_its_scanner_after_one_of_another_backend (void)
{
  static const struct
  {
    const char *backend;
    SANE_Word vendor, product;
    int number;
  } jobs[] = {
    { "hp5590", 0x03f0, 0x1705, 40 },
    { "pixma", 0x04a9, 0x173a, 41 },
    { "hp5590", 0x03f0, 0x1705, 40 },
  };
  size_t i;

  for (i = 0; i < sizeof jobs / sizeof jobs[0]; i++)
    {
      engine_handle *h;
      SANE_Status status;

      attach_scanner (jobs[i].vendor, jobs[i].product);
      port.is_hp5590 = strcmp (jobs[i].backend, "hp5590") == 0;
      port.answers = 1;
      status = engine_open_usb (jobs[i].backend, descriptor (jobs[i].number),
                                &h);
      CHECK_EQ (status, SANE_STATUS_GOOD);
      CHECK_EQ (port.strays, 0);
      if (status == SANE_STATUS_GOOD)
        engine_close (h);
    }
  port.attached = 0;
}

/* hp5590 reads ahead: with the first Page of a stack of short sheets, all of the
   second sheet and the head of the third.  Each Page is white as far as its sheet
   goes, up to its edge, and then black, as the backend is asked for.  */
static void
hp5590_gives_each_short_sheet_of_a_stack_its_page (void)
{
  enum { PAGE_ROWS = 1400 };
  /* After the last sheet has been read ahead, the scanner may have nothing
     left.  */
  static const struct { int sheets, says_empty; } stacks[] = { { 6, 0 }, { 2, 1 } };
  uint64_t expected = FNV1A_START;
  size_t i;
  int n;

  for (n = 0; n < PAGE_ROWS * SHEET_ROW_BYTES; n++)
    expected = fnv1a (expected, n < SHEET_ROWS * SHEET_ROW_BYTES ? 0 : 0xff);
  for (i = 0; i < sizeof stacks / sizeof stacks[0]; i++)
    {
      attach_scanner (0x03f0, 0x1705);
      port.is_hp5590 = 1;
      port.sheets = stacks[i].sheets;
      CHECK_EQ (engine_open_usb ("hp5590", descriptor (40), &engine),
                SANE_STATUS_GOOD);
      backend = engine->backend;
      handle = engine->sane;
      set_string (SANE_NAME_SCAN_SOURCE, "ADF");
      set_string (SANE_NAME_SCAN_MODE, SANE_VALUE_SCAN_MODE_LINEART);
      set_number (SANE_NAME_SCAN_RESOLUTION, 100);
      set_string ("trailing-lines-mode", "black");
      for (n = 0; n < stacks[i].sheets; n++)
        {
          page_reader r;

          CHECK_EQ (stream_page (&r, -1), SANE_STATUS_GOOD);
          CHECK_EQ (r.frames[0].bytes, PAGE_ROWS * SHEET_ROW_BYTES);
          CHECK (r.frames[0].hash == expected);
          port.says_empty = stacks[i].says_empty;
        }
      engine_close (engine);
    }
  port.attached = 0;
}

/* ---- what hp finds out of its scanner at the open -------------------------- */

/* What a handle offers, in words.  */
typedef char option_text[8192];

static void
describe_options (engine_handle *h, option_text text)
{
  FILE *out = fmemopen (text, sizeof (option_text), "w");
  const SANE_Option_Descriptor *d;
  SANE_Int i, j;

  for (i = 0; (d = engine_get_option_descriptor (h, i)) != NULL; i++)
    {
      fprintf (out, "%s, size %d, cap %d:", d->name, d->size, d->cap);
      if (d->constraint_type == SANE_CONSTRAINT_RANGE)
        fprintf (out, " %d..%d", d->constraint.range->min,
                 d->constraint.range->max);
      if (d->constraint_type == SANE_CONSTRAINT_STRING_LIST)
        for (j = 0; d->constraint.string_list[j]; j++)
          fprintf (out, " %s", d->constraint.string_list[j]);
      fprintf (out, "\n");
    }
  CHECK_EQ (fclose (out), 0);
}

static void
attach_hp_model (SANE_Word product, int model)
{
  attach_scanner (0x03f0, product);
  port.speaks_scl = 1;
  port.model = model;
}

static void
attach_hp_scanner (void)
{
  attach_hp_model (0x0101, SCL_MODEL_4100C);
}

/* Opens hp's scanner on a descriptor of that NUMBER, describes what it offers
   and closes it.  hp asks its scanner nothing while it knows it, which it does
   after a good open on the same number.  */
static SANE_Status
open_hp (int number, option_text options)
{
  engine_handle *h;
  SANE_Status status;

  port.transfers = port.failed = 0;
  port.answer_length = 0;
  status = engine_open_usb ("hp", descriptor (number), &h);
  options[0] = '\0';
  if (status == SANE_STATUS_GOOD)
    {
      describe_options (h, options);
      engine_close (h);
    }
  return status;
}

/* Opens hp's scanner, which answers again, on that NUMBER after an open that
   went wrong as WHAT says, at transfer AT: it has to offer ALL.  */
static void
check_next_open (int number, const option_text all, const char *what, int at)
{
  option_text options;

  port.silent_from = port.silent_to = port.empty_from = 0;
  port.unknown = -1;
  if (open_hp (number, options) != SANE_STATUS_GOOD
      || strcmp (options, all) != 0)
    {
      fprintf (stderr, "the open after %s %d offers:\n%s", what, at, options);
      failures++;
    }
}

/* First for good, then for one transfer only, after which hp could go on and
   offer less than its scanner has.  */
static void
hp_open_ends_with_an_error_when_its_scanner_falls_silent (void)
{
  option_text all, options;
  int n, count, for_good;

  attach_hp_scanner ();
  CHECK_EQ (open_hp (40, all), SANE_STATUS_GOOD);
  CHECK (strstr (all, "\nmirror-vertical,") != NULL);
  count = port.transfers;
  for (for_good = 1; for_good >= 0; for_good--)
    for (n = 1; n <= count; n++)
      {
        int number = 40 + n % 2;

        port.silent_from = n;
        port.silent_to = for_good ? INT_MAX : n;
        if (open_hp (number, options) == SANE_STATUS_GOOD || port.failed > 2)
          {
            fprintf (stderr, "silent at transfer %d%s: %d fail, offers:\n%s",
                     n, for_good ? " and on" : "", port.failed, options);
            failures++;
          }
        check_next_open (number, all, "silence at transfer", n);
      }
  port.attached = 0;
}

/* A scanner that is asked too early may send an empty answer, so it is not
   silent.  hp goes on without the option, if it can.  */
static void
hp_opens_or_ends_with_an_error_when_answers_are_empty (void)
{
  option_text all, options;
  SANE_Status status = SANE_STATUS_GOOD;
  int n, count;

  attach_hp_scanner ();
  CHECK_EQ (open_hp (40, all), SANE_STATUS_GOOD);
  count = port.transfers;
  for (n = 1; n <= count; n++)
    {
      int number = 40 + n % 2;

      port.empty_from = n;
      status = open_hp (number, options);
      if (status != SANE_STATUS_GOOD)
        check_next_open (number, all, "empty answers from transfer", n);
    }
  CHECK_EQ (status, SANE_STATUS_GOOD); /* only the last answer was empty */
  port.attached = 0;
}

/* A scanner that is asked too early each time offers all it has: hp reads once
   more after each empty answer, whichever came before it.  */
static void
hp_reads_once_more_after_each_empty_answer (void)
{
  option_text all, options;

  attach_hp_scanner ();
  CHECK_EQ (open_hp (40, all), SANE_STATUS_GOOD);
  CHECK_EQ (port.most_reads, 1);
  port.is_late = 1;
  CHECK_EQ (open_hp (41, options), SANE_STATUS_GOOD);
  CHECK (strcmp (options, all) == 0);
  CHECK_EQ (port.most_reads, 2);
  port.attached = 0;
}

/* When nothing follows an empty answer, hp waits in vain at the second read.
   It does so once in an open, not for each answer.  */
static void
hp_waits_once_for_more_after_an_empty_answer (void)
{
  option_text options;
  int n, count;

  attach_hp_scanner ();
  CHECK_EQ (open_hp (40, options), SANE_STATUS_GOOD);
  count = port.transfers;
  for (n = 1; n <= count; n++)
    {
      port.waits = 0;
      port.empty_from = n;
      open_hp (40 + n % 2, options);
      if (port.waits != 1)
        {
          fprintf (stderr, "empty answers from transfer %d: %d waits\n", n,
                   port.waits);
          failures++;
        }
    }
  port.attached = 0;
}

/* The system makes another device node for the second scanner, so the Engine
   starts hp anew.  hp may not take it for the first, which had the same name.  */
static void
hp_asks_another_scanner_of_the_same_name_for_its_model (void)
{
  option_text alone, options;

  attach_hp_model (0x0601, SCL_MODEL_63X0C);
  CHECK_EQ (open_hp (41, alone), SANE_STATUS_GOOD);
  attach_hp_scanner ();
  CHECK_EQ (open_hp (40, options), SANE_STATUS_GOOD);
  CHECK (strcmp (options, alone) != 0);
  attach_hp_model (0x0601, SCL_MODEL_63X0C);
  port.node = "/dev/zero";
  CHECK_EQ (open_hp (40, options), SANE_STATUS_GOOD);
  CHECK (strcmp (options, alone) == 0);
  port.attached = 0;
}

/* A scanner that does not know what it is asked for says so, or has an error.
   hp opens it without the option, unless it needs that for each scan.  A
   scanner that cannot tell its errors does not open.  */
static void
hp_scanner_that_does_not_know_an_option_opens_without_it (void)
{
  static const int needed[] = {
    SCL_ERRORS, 10323 /* resolution, across */, 10324 /* and down */,
    10325 /* mode */, 10489 /* position, across */, 10490 /* and down */,
  };
  option_text all, options;
  char asked[sizeof port.asked];
  int id, opened = 0;
  size_t i;

  attach_hp_scanner ();
  CHECK_EQ (open_hp (40, all), SANE_STATUS_GOOD);
  memcpy (asked, port.asked, sizeof asked);
  for (id = 0; id < (int) sizeof asked; id++)
    if (asked[id])
      {
        SANE_Status status;
        int can_open = 1;

        for (i = 0; i < sizeof needed / sizeof needed[0]; i++)
          can_open &= id != needed[i];
        /* On another number than before, or hp knows the scanner already.  */
        port.unknown = id;
        status = open_hp (41 + opened % 2, options);
        if ((status == SANE_STATUS_GOOD) != can_open)
          {
            fprintf (stderr, "without %d: status %d\n", id, status);
            failures++;
          }
        opened++;
      }
  CHECK (opened > 50);
  port.attached = 0;
}

/* ---- the log ---------------------------------------------------------------- */

/* A pipe that stands in for the app's end of the log.  */
typedef struct
{
  int fd;   /* for engine_log_to, which owns it from then on */
  int seen; /* the read end, which never blocks */
} log_stand_in;

static log_stand_in
new_log (void)
{
  log_stand_in log;
  int fds[2];
  if (pipe (fds) != 0)
    exit (1);
  fcntl (fds[0], F_SETFL, O_NONBLOCK);
  log.seen = fds[0];
  log.fd = fds[1];
  return log;
}

/* What was logged since the last call, as a string; at most 1 MB.  */
static const char *
logged (log_stand_in log)
{
  static char text[1024 * 1024];
  size_t length = 0;
  ssize_t n;
  while ((n = read (log.seen, text + length, sizeof text - 1 - length)) > 0)
    length += (size_t) n;
  text[length] = '\0';
  return text;
}

static void
check_logged (log_stand_in log, const char *expected)
{
  const char *text = logged (log);
  if (strcmp (text, expected) != 0)
    fprintf (stderr, "logged:\n%s\nexpected:\n%s\n", text, expected);
  CHECK (strcmp (text, expected) == 0);
}

/* Logs as the sane-backends file called BE does.  */
static void
log_as (const char *be, int level, const char *format, ...)
{
  va_list ap;
  va_start (ap, format);
  sanei_debug_log (level, be, format, ap);
  va_end (ap);
}

static void
log_holds_errors_of_the_engine_and_its_backends_and_nothing_of_a_page (void)
{
  log_stand_in log = new_log ();
  engine_handle *h = NULL;
  page_reader r;

  /* The first open logs the test backend's version.  */
  open_test_scanner ();
  engine_log_to (log.fd);
  set_100_pixel_square ();
  CHECK_EQ (stream_page (&r, -1), SANE_STATUS_GOOD);
  close_test_scanner ();
  check_logged (log, "");

  CHECK_EQ (engine_open ("genesys", "0", &h), SANE_STATUS_INVAL);
  CHECK_EQ (engine_open ("test", "nowhere", &h), SANE_STATUS_INVAL);
  check_logged (log, "engine: engine_open: no backend genesys\n"
                     "test: sane_open: device `nowhere' not found\n");
  close (log.seen);
}

static void
log_message_is_one_whole_line_that_leaves_errno_alone (void)
{
  log_stand_in log = new_log ();
  char longest[3000];
  const char *text;

  engine_log_to (log.fd);
  errno = ENODEV;
  log_as ("sanei_usb", 1, "two\nlines, %d\n", 2);
  CHECK_EQ (errno, ENODEV);
  log_as ("sanei_usb", 0, "no line end");
  log_as ("sanei_usb", 1, "\n");
  check_logged (log, "sanei_usb: two lines, 2\nsanei_usb: no line end\n");

  memset (longest, 'x', sizeof longest - 1);
  longest[sizeof longest - 1] = '\0';
  log_as ("test", 1, "%s", longest);
  text = logged (log);
  CHECK_EQ (strlen (text), 1024);
  CHECK (strchr (text, '\n') == text + 1023);
  close (log.seen);
}

static void
log_that_nobody_reads_never_holds_the_engine (void)
{
  static const char line[] = "engine: engine_open: no backend genesys\n";
  log_stand_in log = new_log ();
  engine_handle *h = NULL;
  const char *text;
  int i, lines = 0;

  /* Far more than a pipe holds.  */
  engine_log_to (log.fd);
  for (i = 0; i < 10000; i++)
    CHECK_EQ (engine_open ("genesys", "0", &h), SANE_STATUS_INVAL);
  for (text = logged (log); strncmp (text, line, strlen (line)) == 0;
       text += strlen (line))
    lines++;
  CHECK (lines > 100 && lines < 10000);
  CHECK_EQ (strlen (text), 0);

  /* What comes once it is read again is logged again.  */
  engine_open ("genesys", "0", &h);
  check_logged (log, line);

  /* An app that died has closed its end.  */
  close (log.seen);
  CHECK_EQ (engine_open ("genesys", "0", &h), SANE_STATUS_INVAL);
}

static void
a_second_log_takes_the_place_of_the_first (void)
{
  log_stand_in first = new_log ();
  log_stand_in second = new_log ();
  char byte;

  engine_log_to (first.fd);
  engine_log_to (second.fd);
  log_as ("test", 0, "here");
  check_logged (second, "test: here\n");
  /* The Engine has let go of the first: its reader sees the end.  */
  CHECK_EQ (read (first.seen, &byte, 1), 0);
  close (first.seen);
  close (second.seen);
}

static const struct
{
  const char *name;
  void (*run) (void);
} tests[] = {
  { "gray_page_is_one_header_its_rows_and_a_good_end",
    gray_page_is_one_header_its_rows_and_a_good_end },
  { "colour_16_bit_rows_pass_through_unchanged",
    colour_16_bit_rows_pass_through_unchanged },
  { "three_pass_page_has_a_header_per_colour_frame",
    three_pass_page_has_a_header_per_colour_frame },
  { "page_of_unknown_height_still_ends_cleanly",
    page_of_unknown_height_still_ends_cleanly },
  { "backend_error_ends_the_page_with_its_status",
    backend_error_ends_the_page_with_its_status },
  { "backend_error_right_after_start_never_hangs",
    backend_error_right_after_start_never_hangs },
  { "app_closing_the_pipe_cancels_the_page",
    app_closing_the_pipe_cancels_the_page },
  { "cancel_from_another_thread_ends_the_page_promptly",
    cancel_from_another_thread_ends_the_page_promptly },
  { "sigpipe_stays_ignored_after_every_kind_of_page_end",
    sigpipe_stays_ignored_after_every_kind_of_page_end },
  { "sigpipe_stays_ignored_after_a_pixma_style_reader_is_joined",
    sigpipe_stays_ignored_after_a_pixma_style_reader_is_joined },
  { "app_closing_the_pipe_on_a_later_page_is_a_write_error",
    app_closing_the_pipe_on_a_later_page_is_a_write_error },
  { "large_page_streams_in_bounded_memory",
    large_page_streams_in_bounded_memory },
  { "linked_backends_are_found_by_name",
    linked_backends_are_found_by_name },
  { "release_backends_initialise_and_list_no_device",
    release_backends_initialise_and_list_no_device },
  { "linked_backends_read_their_upstream_conf",
    linked_backends_read_their_upstream_conf },
  { "usb_fd_stays_open_until_its_handle_closes",
    usb_fd_stays_open_until_its_handle_closes },
  { "usb_fd_is_closed_when_no_device_opens",
    usb_fd_is_closed_when_no_device_opens },
  { "opening_a_usb_pixma_asks_for_no_network_socket",
    opening_a_usb_pixma_asks_for_no_network_socket },
  { "usb_open_without_an_fd_is_refused_and_leaves_usb_free",
    usb_open_without_an_fd_is_refused_and_leaves_usb_free },
  { "second_usb_handle_is_busy_until_the_first_closes",
    second_usb_handle_is_busy_until_the_first_closes },
  { "every_release_backend_looks_for_the_scanner_on_each_descriptor",
    every_release_backend_looks_for_the_scanner_on_each_descriptor },
  { "hp5590_opens_its_scanner_after_one_of_another_backend",
    hp5590_opens_its_scanner_after_one_of_another_backend },
  { "hp5590_gives_each_short_sheet_of_a_stack_its_page",
    hp5590_gives_each_short_sheet_of_a_stack_its_page },
  { "hp_open_ends_with_an_error_when_its_scanner_falls_silent",
    hp_open_ends_with_an_error_when_its_scanner_falls_silent },
  { "hp_opens_or_ends_with_an_error_when_answers_are_empty",
    hp_opens_or_ends_with_an_error_when_answers_are_empty },
  { "hp_reads_once_more_after_each_empty_answer",
    hp_reads_once_more_after_each_empty_answer },
  { "hp_waits_once_for_more_after_an_empty_answer",
    hp_waits_once_for_more_after_an_empty_answer },
  { "hp_asks_another_scanner_of_the_same_name_for_its_model",
    hp_asks_another_scanner_of_the_same_name_for_its_model },
  { "hp_scanner_that_does_not_know_an_option_opens_without_it",
    hp_scanner_that_does_not_know_an_option_opens_without_it },
  { "log_holds_errors_of_the_engine_and_its_backends_and_nothing_of_a_page",
    log_holds_errors_of_the_engine_and_its_backends_and_nothing_of_a_page },
  { "log_message_is_one_whole_line_that_leaves_errno_alone",
    log_message_is_one_whole_line_that_leaves_errno_alone },
  { "log_that_nobody_reads_never_holds_the_engine",
    log_that_nobody_reads_never_holds_the_engine },
  { "a_second_log_takes_the_place_of_the_first",
    a_second_log_takes_the_place_of_the_first },
};

int
main (int argc, char **argv)
{
  size_t i;
  int ran = 0;

  /* The app may close its end of the pipe at any time; that must surface
     as a write error, not kill the Engine.  */
  signal (SIGPIPE, SIG_IGN);

  for (i = 0; i < sizeof tests / sizeof tests[0]; i++)
    if (argc < 2 || strcmp (argv[1], tests[i].name) == 0)
      {
        int before = failures;
        tests[i].run ();
        printf ("%s %s\n", failures == before ? "PASS" : "FAIL",
                tests[i].name);
        ran++;
      }
  if (ran == 0)
    {
      fprintf (stderr, "no test called %s\n", argv[1]);
      return 2;
    }
  return failures ? 1 : 0;
}
