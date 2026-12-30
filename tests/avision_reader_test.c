/* scan-engine-android
   Copyright (C) 2026 Petar Popov

   Host test of the avision backend's reader thread.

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

/* Host test of the avision backend's reader thread, without a scanner: the
   real reader, sane_read and sane_cancel, compiled in from avision.c.  Only
   the two USB bulk transfers are replaced, by a stub that answers every
   command with success, except one the test names.  It is no scanner: a test
   fills in the state that sane_open and sane_start would.
   Run one test by name, or all with no argument.  */

#define _GNU_SOURCE /* F_GETPIPE_SZ */
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

/* avision.c calls these in place of the libc functions.  */
static int test_close (int fd);
static int test_fclose (FILE *f);
static FILE *test_fdopen (int fd, const char *mode);
static int test_mkstemp (char *template);

#define close test_close
#define fclose test_fclose
#define fdopen test_fdopen
#define mkstemp test_mkstemp
#define sanei_usb_write_bulk test_usb_write_bulk
#define sanei_usb_read_bulk test_usb_read_bulk
#include "avision.c"
#undef close
#undef fclose
#undef fdopen
#undef mkstemp

static int failures;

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

/* ---- the reader's descriptors ------------------------------------------------- */

static int write_end;        /* of the Page in progress */
static int write_end_closes; /* must be 1 once the Page has ended */

static int
test_close (int fd)
{
  if (fd == write_end)
    write_end_closes++;
  return close (fd);
}

static int
test_fclose (FILE *f)
{
  if (f == NULL)
    {
      fprintf (stderr, "fclose (NULL)\n");
      failures++;
      return EOF;
    }
  if (fileno (f) == write_end)
    write_end_closes++;
  return fclose (f);
}

static int fdopens_until_failure; /* 1: the next one fails; 0: none does */
static int mkstemp_fails;

static FILE *
test_fdopen (int fd, const char *mode)
{
  if (fdopens_until_failure > 0 && --fdopens_until_failure == 0)
    return NULL;
  return fdopen (fd, mode);
}

static int
test_mkstemp (char *template)
{
  return mkstemp_fails ? -1 : mkstemp (template);
}

static int
open_descriptors (void)
{
  int fd, count = 0;

  for (fd = 0; fd < 256; fd++)
    if (fcntl (fd, F_GETFD) >= 0)
      count++;
  return count;
}

/* ---- the USB stub ------------------------------------------------------------ */

#define PATTERN 251 /* image byte I of a Page is I % PATTERN */

static struct
{
  int fail_command;         /* opcode answered with SENSE, or -1 */
  int commands_before_fail; /* how many with that opcode succeed first */
  uint8_t sense;            /* its ADF sense: additional code 0x80, this */
  size_t image_bytes;       /* image data sent so far */
  int hang_command;         /* opcode that ends only once the scan is cancelled, or -1 */
  volatile int hanging;     /* the reader has sent it */
  /* the command in progress */
  int command, failed;
  size_t data_out, data_in;
} usb;

#define ADF_JAM 0x01
#define ADF_EMPTY 0x03

static int scan_cancelled (void);

/* A command, or the data that follows one.  */
SANE_Status
test_usb_write_bulk (SANE_Int dn, const SANE_Byte *buffer, size_t *size)
{
  size_t transfer_length;

  (void) dn;
  if (usb.data_out > 0)
    {
      usb.data_out -= *size;
      return SANE_STATUS_GOOD;
    }
  usb.data_in = 0;
  transfer_length = (size_t) (buffer[6] << 16 | buffer[7] << 8 | buffer[8]);
  switch (buffer[0])
    {
    case AVISION_SCSI_REQUEST_SENSE:
      usb.data_in = buffer[4];
      break;
    case AVISION_SCSI_READ:
      usb.data_in = transfer_length;
      break;
    case AVISION_SCSI_SET_WINDOW:
      usb.data_out = transfer_length;
      break;
    }
  usb.command = buffer[0];
  usb.failed = usb.command == usb.fail_command
               && usb.commands_before_fail-- <= 0;
  if (usb.command == usb.hang_command)
    for (usb.hanging = 1; !scan_cancelled ();)
      usleep (1000);
  return SANE_STATUS_GOOD;
}

/* The data a command asked for, then its status byte.  */
SANE_Status
test_usb_read_bulk (SANE_Int dn, SANE_Byte *buffer, size_t *size)
{
  const uint8_t sense[22] = { [0] = 0xf0, [2] = 0x02,
                              [12] = 0x80, [13] = usb.sense };
  size_t i;

  (void) dn;
  if (usb.data_in == 0)
    {
      buffer[0] = usb.failed ? AVISION_USB_REQUEST_SENSE : AVISION_USB_GOOD;
      *size = 1;
      return SANE_STATUS_GOOD;
    }
  if (*size > usb.data_in)
    *size = usb.data_in;
  for (i = 0; i < *size; i++)
    buffer[i] = usb.command == AVISION_SCSI_REQUEST_SENSE
                  ? sense[i % sizeof sense]
                  : (uint8_t) (usb.image_bytes++ % PATTERN);
  usb.data_in -= *size;
  return SANE_STATUS_GOOD;
}

/* Answers the command OPCODE with the ADF error SENSE, after AFTER of them
   have succeeded.  */
static void
fail_command (int opcode, int after, uint8_t sense)
{
  usb.fail_command = opcode;
  usb.commands_before_fail = after;
  usb.sense = sense;
}

/* ---- one Page ------------------------------------------------------------------ */

#define BYTES_PER_LINE 99 /* whole colour pixels */
#define LINES 30 /* a Page smaller than a stdio buffer */
#define PAGE_BYTES (BYTES_PER_LINE * LINES)

static Avision_HWEntry hw_entry;
static Avision_Device device;
static Avision_Scanner scanner;
static int descriptors_before;

static int
scan_cancelled (void)
{
  return *(volatile int *) &scanner.cancelled;
}

/* A gray flatbed Page, as sane_open and the options leave it.  */
static void
prepare_scanner (void)
{
  memset (&hw_entry, 0, sizeof hw_entry);
  memset (&device, 0, sizeof device);
  memset (&scanner, 0, sizeof scanner);
  memset (&usb, 0, sizeof usb);
  usb.fail_command = usb.hang_command = -1;
  fdopens_until_failure = mkstemp_fails = 0;

  device.hw = &hw_entry;
  device.read_stripe_size = 8;
  scanner.hw = &device;
  scanner.av_con.connection_type = AV_USB;
  scanner.av_con.usb_status = AVISION_USB_BULK_STATUS;
  scanner.c_mode = AV_GRAYSCALE;
  scanner.params.bytes_per_line = BYTES_PER_LINE;
  scanner.params.lines = LINES;
  scanner.avdimen.xres = scanner.avdimen.hw_xres = 300;
  scanner.avdimen.yres = scanner.avdimen.hw_yres = 300;
  scanner.avdimen.hw_bytes_per_line = BYTES_PER_LINE;
  scanner.avdimen.hw_pixels_per_line = BYTES_PER_LINE;
  scanner.avdimen.hw_lines = LINES;
  sanei_thread_initialize (scanner.reader_pid);
  scanner.read_fds = -1;
}

/* An ADF that scans the front of a sheet, turns it over and scans the back in
   the same run of the reader.  The user wants the back page turned upright,
   for which the reader sets the scan window between the two.  */
static void
prepare_flipping_duplex_scanner (void)
{
  int fd;

  prepare_scanner ();
  hw_entry.feature_type = AV_ADF_FLIPPING_DUPLEX;
  scanner.source_mode = AV_ADF_DUPLEX;
  scanner.val[OPT_ADF_FLIP].w = SANE_TRUE;
  strcpy (scanner.duplex_rear_fname, "/tmp/avision-reader-test-XXXXXX");
  if ((fd = mkstemp (scanner.duplex_rear_fname)) < 0)
    abort ();
  close (fd);
}

/* What sane_start does once the scanner is set up.  */
static void
start_page (void)
{
  int fds[2];

  descriptors_before = open_descriptors ();
  if (pipe (fds) < 0)
    abort ();
  scanner.cancelled = SANE_FALSE;
  scanner.scanning = SANE_TRUE;
  scanner.page += 1;
  scanner.read_fds = fds[0];
  scanner.write_fds = fds[1];
  write_end = fds[1];
  write_end_closes = 0;
  usb.image_bytes = 0;
  scanner.reader_pid = sanei_thread_begin (reader_process, &scanner);
}

/* Reads the Page to its end, as a frontend does.  Returns the status that
   ended it, and in *BYTES how many bytes came before it, up to the first that
   is not the scanner's.  */
static SANE_Status
read_to_end (size_t *bytes)
{
  SANE_Byte buffer[1000];
  SANE_Int i, length;
  SANE_Status status;
  int wrong = 0;

  *bytes = 0;
  while ((status = sane_read (&scanner, buffer, sizeof buffer, &length))
         == SANE_STATUS_GOOD)
    for (i = 0; i < length && !wrong; i++)
      if (buffer[i] == *bytes % PATTERN)
        ++*bytes;
      else
        wrong = 1;
  return status;
}

/* The reader has ended and closed what it opened, the write end once: by a
   second close another thread could lose a descriptor of its own.  */
#define CHECK_ALL_CLOSED()                                                 \
  do                                                                       \
    {                                                                      \
      CHECK_EQ (write_end_closes, 1);                                      \
      CHECK_EQ (open_descriptors (), descriptors_before);                  \
    }                                                                      \
  while (0)

/* ---- tests ----------------------------------------------------------------------- */

static void
page_ends_with_all_its_rows (void)
{
  size_t bytes;

  prepare_scanner ();
  start_page ();
  CHECK_EQ (read_to_end (&bytes), SANE_STATUS_EOF);
  CHECK_EQ (bytes, PAGE_BYTES);
  CHECK_ALL_CLOSED ();
}

static void
check_failure_before_the_read_loop (SANE_Status expected)
{
  size_t bytes;

  start_page ();
  CHECK_EQ (read_to_end (&bytes), expected);
  CHECK_EQ (bytes, 0);
  CHECK_ALL_CLOSED ();
}

static void
command_failing_before_the_read_loop_ends_the_page (void)
{
  int offset_compensation;

  /* With offset compensation, a temporary file is open too.  */
  for (offset_compensation = 0; offset_compensation < 2; offset_compensation++)
    {
      prepare_scanner ();
      device.adf_offset_compensation = offset_compensation;
      fail_command (AVISION_SCSI_RESERVE_UNIT, 0, ADF_JAM);
      check_failure_before_the_read_loop (SANE_STATUS_JAMMED);

      prepare_scanner ();
      device.adf_offset_compensation = offset_compensation;
      fail_command (AVISION_SCSI_SCAN, 0, ADF_EMPTY);
      check_failure_before_the_read_loop (SANE_STATUS_NO_DOCS);

      /* The stub's image data makes no sense as an acceleration table.  */
      prepare_scanner ();
      device.adf_offset_compensation = offset_compensation;
      hw_entry.feature_type = AV_ACCEL_TABLE;
      check_failure_before_the_read_loop (SANE_STATUS_INVAL);
    }
}

static void
file_failing_before_the_read_loop_ends_the_page (void)
{
  /* the pipe's FILE */
  prepare_scanner ();
  fdopens_until_failure = 1;
  check_failure_before_the_read_loop (SANE_STATUS_NO_MEM);

  /* the temporary file for ADF offset compensation, then its FILE */
  prepare_scanner ();
  device.adf_offset_compensation = SANE_TRUE;
  mkstemp_fails = 1;
  check_failure_before_the_read_loop (SANE_STATUS_NO_MEM);
  prepare_scanner ();
  device.adf_offset_compensation = SANE_TRUE;
  fdopens_until_failure = 2;
  check_failure_before_the_read_loop (SANE_STATUS_NO_MEM);
}

static void
rear_file_failing_before_the_read_loop_ends_the_page (void)
{
  prepare_scanner ();
  scanner.avdimen.interlaced_duplex = SANE_TRUE;
  strcpy (scanner.duplex_rear_fname, "/nonexistent/rear");
  check_failure_before_the_read_loop (SANE_STATUS_IO_ERROR);
}

static void
failure_in_the_read_loop_ends_the_page (void)
{
  size_t bytes;

  prepare_scanner ();
  fail_command (AVISION_SCSI_READ, 2, ADF_JAM);
  start_page ();
  CHECK_EQ (read_to_end (&bytes), SANE_STATUS_JAMMED);
  CHECK_ALL_CLOSED ();
}

/* Cancels the scan while the reader waits for the command OPCODE.  */
static void
check_cancel_during (int opcode)
{
  usb.hang_command = opcode;
  start_page ();
  while (!usb.hanging)
    usleep (1000);
  sane_cancel (&scanner);
  CHECK_ALL_CLOSED ();
}

static void
cancel_ends_a_reader_in_a_usb_transfer (void)
{
  prepare_scanner ();
  check_cancel_during (AVISION_SCSI_READ);
}

/* The reader then has less data than the distance between the colour rows.  */
static void
cancel_before_the_first_rows_of_a_colour_page_ends_the_reader (void)
{
  prepare_scanner ();
  scanner.c_mode = AV_TRUECOLOR;
  scanner.avdimen.line_difference = 8;
  check_cancel_during (AVISION_SCSI_SCAN);
}

static void
cancel_ends_a_reader_that_waits_for_room_in_the_pipe (void)
{
  int in_pipe = 0, capacity;

  prepare_scanner ();
  scanner.params.lines = scanner.avdimen.hw_lines = 100 * LINES;
  start_page ();
  capacity = fcntl (scanner.read_fds, F_GETPIPE_SZ);
  while (in_pipe < capacity)
    {
      usleep (1000);
      ioctl (scanner.read_fds, FIONREAD, &in_pipe);
    }
  sane_cancel (&scanner);
  CHECK_ALL_CLOSED ();
}

static void
flipping_duplex_front_page_ends_with_all_its_rows (void)
{
  size_t bytes;
  int offset_compensation;

  for (offset_compensation = 0; offset_compensation < 2; offset_compensation++)
    {
      prepare_flipping_duplex_scanner ();
      device.adf_offset_compensation = offset_compensation;

      start_page ();
      CHECK_EQ (read_to_end (&bytes), SANE_STATUS_EOF);
      CHECK_EQ (bytes, PAGE_BYTES);
      CHECK_ALL_CLOSED ();

      /* The back page is in the rear file, its rows in another order.  */
      start_page ();
      CHECK_EQ (read_to_end (&bytes), SANE_STATUS_EOF);
      CHECK_ALL_CLOSED ();
      unlink (scanner.duplex_rear_fname);
    }
}

static void
flipping_duplex_front_page_that_fails_ends (void)
{
  size_t bytes;

  /* a jam under the front page */
  prepare_flipping_duplex_scanner ();
  fail_command (AVISION_SCSI_READ, 2, ADF_JAM);
  start_page ();
  CHECK_EQ (read_to_end (&bytes), SANE_STATUS_JAMMED);
  CHECK_ALL_CLOSED ();
  unlink (scanner.duplex_rear_fname);

  /* the scan window for the back page */
  prepare_flipping_duplex_scanner ();
  fail_command (AVISION_SCSI_SET_WINDOW, 0, ADF_JAM);
  start_page ();
  CHECK_EQ (read_to_end (&bytes), SANE_STATUS_JAMMED);
  CHECK_EQ (bytes, PAGE_BYTES);
  CHECK_ALL_CLOSED ();
  unlink (scanner.duplex_rear_fname);

  /* the back page: the second reserve_unit of the run */
  prepare_flipping_duplex_scanner ();
  fail_command (AVISION_SCSI_RESERVE_UNIT, 1, ADF_JAM);
  start_page ();
  CHECK_EQ (read_to_end (&bytes), SANE_STATUS_JAMMED);
  CHECK_EQ (bytes, PAGE_BYTES);
  CHECK_ALL_CLOSED ();
  unlink (scanner.duplex_rear_fname);
}

static void
cancel_ends_a_flipping_duplex_front_page (void)
{
  prepare_flipping_duplex_scanner ();
  check_cancel_during (AVISION_SCSI_READ);
  unlink (scanner.duplex_rear_fname);
}

static const struct
{
  const char *name;
  void (*run) (void);
} tests[] = {
  { "page_ends_with_all_its_rows",
    page_ends_with_all_its_rows },
  { "command_failing_before_the_read_loop_ends_the_page",
    command_failing_before_the_read_loop_ends_the_page },
  { "file_failing_before_the_read_loop_ends_the_page",
    file_failing_before_the_read_loop_ends_the_page },
  { "rear_file_failing_before_the_read_loop_ends_the_page",
    rear_file_failing_before_the_read_loop_ends_the_page },
  { "failure_in_the_read_loop_ends_the_page",
    failure_in_the_read_loop_ends_the_page },
  { "cancel_ends_a_reader_in_a_usb_transfer",
    cancel_ends_a_reader_in_a_usb_transfer },
  { "cancel_before_the_first_rows_of_a_colour_page_ends_the_reader",
    cancel_before_the_first_rows_of_a_colour_page_ends_the_reader },
  { "cancel_ends_a_reader_that_waits_for_room_in_the_pipe",
    cancel_ends_a_reader_that_waits_for_room_in_the_pipe },
  { "flipping_duplex_front_page_ends_with_all_its_rows",
    flipping_duplex_front_page_ends_with_all_its_rows },
  { "flipping_duplex_front_page_that_fails_ends",
    flipping_duplex_front_page_that_fails_ends },
  { "cancel_ends_a_flipping_duplex_front_page",
    cancel_ends_a_flipping_duplex_front_page },
};

static void
report_hang (int signal)
{
  static const char message[] = "hangs: a wait for the reader does not end\n";
  (void) signal;
  if (write (STDERR_FILENO, message, sizeof message - 1) < 0)
    _exit (2);
  _exit (1);
}

int
main (int argc, char **argv)
{
  size_t i;
  int ran = 0;

  signal (SIGPIPE, SIG_IGN); /* as the Engine */
  signal (SIGALRM, report_hang);

  for (i = 0; i < sizeof tests / sizeof tests[0]; i++)
    if (argc < 2 || strcmp (argv[1], tests[i].name) == 0)
      {
        int before = failures;
        alarm (10);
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
