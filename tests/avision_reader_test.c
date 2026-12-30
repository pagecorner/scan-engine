/* scan-engine-android
   Copyright (C) 2026 Petar Popov

   Host test of the avision backend's reader thread and temporary files.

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

/* Host test of the avision backend without a scanner: the real code, compiled
   in from avision.c.  The sanei_usb functions that reach a scanner are
   replaced by a stub, which answers every command with success, except one the
   test names; the libc calls that open and close files are counted or made to
   fail.  The stub is no scanner: it says what a test needs to get on, not what
   a real one answers.

   The tests of the reader thread fill in the state that sane_open and
   sane_start leave.  The tests of the temporary files open a scanner of
   avision's device list with sane_open and scan with sane_start.  As for an
   app on Android, there is no /tmp: mkstemp refuses it, and TMPDIR names a
   directory of the test's own, which has to be empty after every test.
   Run one test by name, or all with no argument.  */

#define _GNU_SOURCE /* F_GETPIPE_SZ */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/wait.h>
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
#define sleep(seconds) ((void) (seconds)) /* for a scanner to get ready */
#define sanei_usb_open test_usb_open
#define sanei_usb_close test_usb_close
#define sanei_usb_get_vendor_product_byname test_usb_ids
#define sanei_usb_write_bulk test_usb_write_bulk
#define sanei_usb_read_bulk test_usb_read_bulk
#include "avision.c"

/* The backend's sane_close.  SANE's macro of that name builds the function's
   name from the word close, which the macro above replaces: it can be called
   only from here, before the #undef.  */
static void
backend_close (SANE_Handle handle)
{
  sane_close (handle);
}

#undef close
#undef fclose
#undef fdopen
#undef mkstemp
#undef sleep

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
  if (mkstemp_fails || strncmp (template, "/tmp/", 5) == 0)
    {
      errno = ENOENT;
      return -1;
    }
  return mkstemp (template);
}

static char temp_dir[] = "avision-reader-test-XXXXXX"; /* TMPDIR */

static int
files_in_temp_dir (void)
{
  DIR *dir = opendir (temp_dir);
  struct dirent *entry;
  int count = 0;

  if (!dir)
    abort ();
  while ((entry = readdir (dir)))
    if (entry->d_name[0] != '.')
      {
        fprintf (stderr, "left behind: %s\n", entry->d_name);
        count++;
      }
  closedir (dir);
  return count;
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
  const char *name;         /* its device name */
  int open_count;
  const Avision_HWEntry *model; /* the scanner that an inquiry finds */
  /* the command in progress */
  int command, failed;
  size_t data_out, data_in;
  int sends_pattern;        /* as data_in, or else: */
  uint8_t answer[256];
} usb;

#define ADF_JAM 0x01
#define ADF_EMPTY 0x03
#define ADF_PAPER_END 0x04

static int scan_cancelled (void);

SANE_Status
test_usb_open (SANE_String_Const name, SANE_Int *dn)
{
  if (strcmp (name, usb.name) != 0 || usb.open_count > 0)
    return SANE_STATUS_INVAL; /* as sanei_usb_open */
  usb.open_count++;
  *dn = 0;
  return SANE_STATUS_GOOD;
}

void
test_usb_close (SANE_Int dn)
{
  (void) dn;
  usb.open_count--;
}

SANE_Status
test_usb_ids (SANE_String_Const name, SANE_Word *vendor, SANE_Word *product)
{
  (void) name;
  *vendor = usb.model->usb_vendor;
  *product = usb.model->usb_product;
  return SANE_STATUS_GOOD;
}

/* What the scanner says of itself.  One that turns the sheet over is a flatbed
   with an ADF attached, any other but one for film is sheet-fed and scans both
   sides of a sheet at once.  All scan in gray.  */
static void
answer_inquiry (void)
{
  int flips = (usb.model->feature_type & AV_ADF_FLIPPING_DUPLEX) != 0;
  int film = (usb.model->feature_type & AV_FILMSCANNER) != 0;

  if (usb.model->scsi_mfg)
    memcpy (usb.answer + 8, usb.model->scsi_mfg,
            strlen (usb.model->scsi_mfg));
  if (usb.model->scsi_model)
    memcpy (usb.answer + 16, usb.model->scsi_model,
            strlen (usb.model->scsi_model));
  usb.answer[37] = usb.answer[38] = 6;     /* 600 dpi */
  usb.answer[61] = 1 << 4;                 /* 8 bits per channel */
  usb.answer[62] = flips  ? 1 << 7 | 1 << 5  /* flatbed, ADF */
                   : film ? 1 << 3
                          : 1 << 6 | 1 << 2; /* roller, duplex */
  usb.answer[93] = flips ? 1 << 7 : 0;     /* detects accessories */
}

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
  usb.sends_pattern = 0;
  memset (usb.answer, 0, sizeof usb.answer);
  transfer_length = (size_t) (buffer[6] << 16 | buffer[7] << 8 | buffer[8]);
  switch (buffer[0])
    {
    case AVISION_SCSI_REQUEST_SENSE:
      usb.data_in = buffer[4];
      usb.answer[0] = 0xf0;
      usb.answer[2] = 0x02;
      usb.answer[12] = 0x80;
      usb.answer[13] = usb.sense;
      break;
    case AVISION_SCSI_INQUIRY:
      usb.data_in = buffer[4];
      answer_inquiry ();
      break;
    case AVISION_SCSI_MEDIA_CHECK:
      usb.data_in = buffer[4];
      usb.answer[0] = 1; /* paper in the ADF */
      break;
    case AVISION_SCSI_READ:
      usb.data_in = transfer_length;
      usb.sends_pattern =
        buffer[2] == AVISION_DATATYPECODE_READ_IMAGE_DATA
        || buffer[2] == AVISION_DATATYPECODE_ACCELERATION_TABLE;
      if (buffer[2] == AVISION_DATATYPECODE_DETECT_ACCESSORIES)
        usb.answer[0] = 1; /* an ADF */
      break;
    case AVISION_SCSI_SET_WINDOW:
    case AVISION_SCSI_SEND:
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
    buffer[i] = usb.sends_pattern ? (uint8_t) (usb.image_bytes++ % PATTERN)
                                  : usb.answer[i % sizeof usb.answer];
  usb.data_in -= *size;
  return SANE_STATUS_GOOD;
}

/* Waits until the reader has sent the command that hangs.  */
static void
wait_until_hanging (void)
{
  while (!usb.hanging)
    usleep (1000);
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
static Avision_Scanner *opened; /* by sane_open, in place of SCANNER */
static int descriptors_before;

static int
scan_cancelled (void)
{
  return *(volatile int *) &(opened ? opened : &scanner)->cancelled;
}

static void
reset_stubs (void)
{
  memset (&usb, 0, sizeof usb);
  usb.fail_command = usb.hang_command = -1;
  fdopens_until_failure = mkstemp_fails = 0;
}

/* A gray flatbed Page, as sane_open and the options leave it.  */
static void
prepare_scanner (void)
{
  memset (&hw_entry, 0, sizeof hw_entry);
  memset (&device, 0, sizeof device);
  memset (&scanner, 0, sizeof scanner);
  reset_stubs ();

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
  scanner.duplex_rear_fd = -1;
}

/* An ADF that scans the front of a sheet, turns it over and scans the back in
   the same run of the reader.  The user wants the back page turned upright,
   for which the reader sets the scan window between the two.  */
static void
prepare_flipping_duplex_scanner (void)
{
  prepare_scanner ();
  hw_entry.feature_type = AV_ADF_FLIPPING_DUPLEX;
  scanner.source_mode = AV_ADF_DUPLEX;
  scanner.val[OPT_ADF_FLIP].w = SANE_TRUE;
  if ((scanner.duplex_rear_fd = open_temp_file ()) < 0)
    abort ();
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

      /* The pattern makes no sense as an acceleration table.  */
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
  scanner.duplex_rear_fd = -1; /* not to be opened */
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
  wait_until_hanging ();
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

/* Reads the back page of a sheet that was turned over, which comes from the
   rear file with the row scanned last on top.  Returns how many rows are right.
   Upstream misplaces one, the last one scanned: the second row of the page and
   its last one are not looked at.  */
static int
read_flipped_back_page (void)
{
  static SANE_Byte page[2 * PAGE_BYTES];
  SANE_Int length;
  size_t bytes = 0, row, i;
  int right = 0;

  while (sane_read (&scanner, page + bytes, (SANE_Int) (sizeof page - bytes),
                    &length)
         == SANE_STATUS_GOOD)
    bytes += (size_t) length;
  CHECK_EQ (bytes, PAGE_BYTES);
  for (row = 0; row < LINES - 1; row++)
    {
      size_t scanned = PAGE_BYTES + (LINES - 2 - row) * BYTES_PER_LINE;
      for (i = 0; i < BYTES_PER_LINE; i++)
        if (page[row * BYTES_PER_LINE + i] != (scanned + i) % PATTERN)
          break;
      right += row != 1 && i == BYTES_PER_LINE;
    }
  return right;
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

      start_page ();
      CHECK_EQ (read_flipped_back_page (), LINES - 2);
      CHECK_ALL_CLOSED ();
      close (scanner.duplex_rear_fd);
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
  close (scanner.duplex_rear_fd);

  /* the scan window for the back page */
  prepare_flipping_duplex_scanner ();
  fail_command (AVISION_SCSI_SET_WINDOW, 0, ADF_JAM);
  start_page ();
  CHECK_EQ (read_to_end (&bytes), SANE_STATUS_JAMMED);
  CHECK_EQ (bytes, PAGE_BYTES);
  CHECK_ALL_CLOSED ();
  close (scanner.duplex_rear_fd);

  /* the back page: the second reserve_unit of the run */
  prepare_flipping_duplex_scanner ();
  fail_command (AVISION_SCSI_RESERVE_UNIT, 1, ADF_JAM);
  start_page ();
  CHECK_EQ (read_to_end (&bytes), SANE_STATUS_JAMMED);
  CHECK_EQ (bytes, PAGE_BYTES);
  CHECK_ALL_CLOSED ();
  close (scanner.duplex_rear_fd);
}

static void
cancel_ends_a_flipping_duplex_front_page (void)
{
  prepare_flipping_duplex_scanner ();
  check_cancel_during (AVISION_SCSI_READ);
  close (scanner.duplex_rear_fd);
}

/* ---- the temporary files: scanners that sane_open opens --------------------------- */

/* Scans both sides at once, a row of each in turn, and the back 12.7 mm late:
   it needs a file for the back page and one for each page's offset.  */
#define AV122 0x0638, 0x0a33
#define SCANJET_8270 0x03f0, 0x3905 /* turns the sheet over */
#define DIMAGE_ELITE_II 0x0686, 0x4004 /* for film */

/* Opens the scanner of avision's device list with these USB ids.  */
static SANE_Status
open_scanner (SANE_Word vendor, SANE_Word product)
{
  static char name[32];
  SANE_Handle handle = NULL;
  SANE_Status status;

  descriptors_before = open_descriptors ();
  write_end = -1;
  for (attaching_hw = Avision_Device_List;
       attaching_hw->usb_vendor != vendor
       || attaching_hw->usb_product != product;
       attaching_hw++)
    if (!attaching_hw->real_mfg)
      abort ();
  usb.model = attaching_hw;
  snprintf (name, sizeof name, "test:%04x:%04x", (unsigned) vendor,
            (unsigned) product);
  usb.name = name;
  CHECK_EQ (attach (name, AV_USB, NULL), SANE_STATUS_GOOD);
  status = sane_open (name, &handle);
  opened = status == SANE_STATUS_GOOD ? handle : NULL;
  return status;
}

/* sane_open or sane_close has left nothing open.  */
static void
check_closed (void)
{
  CHECK_EQ (usb.open_count, 0);
  CHECK_EQ (first_handle == NULL, 1);
  CHECK_EQ (open_descriptors (), descriptors_before);
}

static void
close_scanner (void)
{
  backend_close (opened);
  opened = NULL;
  check_closed ();
}

static void
set_option (int option, void *value)
{
  CHECK_EQ (sane_control_option (opened, option, SANE_ACTION_SET_VALUE, value,
                                 NULL),
            SANE_STATUS_GOOD);
}

/* Opens the AV122 for both sides of a small sheet, in gray.  */
static int
open_two_sided_scanner (void)
{
  SANE_Word resolution = 150;
  SANE_Word width = SANE_FIX (20), height = SANE_FIX (50.8);
  SANE_Status status;

  reset_stubs ();
  status = open_scanner (AV122);
  CHECK_EQ (status, SANE_STATUS_GOOD);
  if (status != SANE_STATUS_GOOD)
    return 0;
  set_option (OPT_MODE, SANE_VALUE_SCAN_MODE_GRAY);
  set_option (OPT_SOURCE, "ADF Duplex");
  set_option (OPT_RESOLUTION, &resolution);
  set_option (OPT_BR_X, &width);
  set_option (OPT_BR_Y, &height);
  return 1;
}

#define SHEET_ROWS 296 /* 50.8 mm at 150 dpi, in whole stripes of 8 rows */
#define BACK_OFFSET 75 /* 12.7 mm */

/* Scans one side of a sheet, of which the scanner has sent row FIRST and then
   every second one.  Returns how many of those rows came before the page
   ended, or -1 for a byte that is not theirs.  */
static int
scan_side (size_t first)
{
  static SANE_Byte page[SHEET_ROWS * 1000];
  SANE_Parameters params;
  SANE_Status status;
  SANE_Int length;
  size_t bytes = 0, i, row_bytes;

  CHECK_EQ (sane_start (opened), SANE_STATUS_GOOD);
  sane_get_parameters (opened, &params);
  row_bytes = (size_t) params.bytes_per_line;
  while ((status = sane_read (opened, page + bytes,
                              (SANE_Int) (sizeof page - bytes), &length))
         == SANE_STATUS_GOOD)
    bytes += (size_t) length;
  CHECK_EQ (status, SANE_STATUS_EOF);
  CHECK_EQ (bytes % row_bytes, 0);
  for (i = 0; i < bytes; i++)
    if (page[i]
        != ((first + 2 * (i / row_bytes)) * row_bytes + i % row_bytes)
             % PATTERN)
      return -1;
  return (int) (bytes / row_bytes);
}

static void
two_sided_scanner_scans_both_sides_without_tmp (void)
{
  if (!open_two_sided_scanner ())
    return;
  CHECK_EQ (files_in_temp_dir (), 0);
  CHECK_EQ (scan_side (0), SHEET_ROWS);
  CHECK_EQ (scan_side (1 + 2 * BACK_OFFSET), SHEET_ROWS - BACK_OFFSET);

  /* A shorter sheet ends with the 26th read of 8 rows: nothing of the first
     sheet's back page may follow its own.  */
  usb.image_bytes = 0;
  fail_command (AVISION_SCSI_READ, 25, ADF_PAPER_END);
  CHECK_EQ (scan_side (0), 26 * 8 / 2);
  CHECK_EQ (scan_side (1 + 2 * BACK_OFFSET), 26 * 8 / 2 - BACK_OFFSET);
  close_scanner ();
}

static void
check_opens_with_a_file (SANE_Word vendor, SANE_Word product)
{
  reset_stubs ();
  CHECK_EQ (open_scanner (vendor, product), SANE_STATUS_GOOD);
  CHECK_EQ (open_descriptors (), descriptors_before + 1);
  if (opened)
    close_scanner ();
}

static void
every_kind_that_needs_a_temporary_file_opens_without_tmp (void)
{
  check_opens_with_a_file (AV122);
  check_opens_with_a_file (SCANJET_8270);
  check_opens_with_a_file (DIMAGE_ELITE_II);
}

static void
scanner_that_gets_no_temporary_file_is_closed_again (void)
{
  reset_stubs ();
  setenv ("TMPDIR", "/nonexistent", 1);
  CHECK_EQ (open_scanner (AV122), SANE_STATUS_NO_MEM);
  setenv ("TMPDIR", temp_dir, 1);
  check_closed ();
}

/* sane_open calibrates it, after it has made the file.  */
static void
film_scanner_that_fails_to_calibrate_is_closed_again (void)
{
  reset_stubs ();
  fail_command (AVISION_SCSI_SET_WINDOW, 0, ADF_JAM);
  CHECK_EQ (open_scanner (DIMAGE_ELITE_II), SANE_STATUS_JAMMED);
  check_closed ();

  /* the calibration's first read, after the one for the film holder */
  reset_stubs ();
  fail_command (AVISION_SCSI_READ, 1, ADF_JAM);
  CHECK_EQ (open_scanner (DIMAGE_ELITE_II), SANE_STATUS_JAMMED);
  check_closed ();
}

static void
cancelled_two_sided_scan_leaves_no_temporary_file (void)
{
  if (!open_two_sided_scanner ())
    return;
  usb.hang_command = AVISION_SCSI_READ;
  CHECK_EQ (sane_start (opened), SANE_STATUS_GOOD);
  wait_until_hanging ();
  sane_cancel (opened);
  CHECK_EQ (files_in_temp_dir (), 0);
  close_scanner ();
}

/* A process that dies in a two-sided scan, both files in use, as the Engine's
   does when the app goes.  */
static void
killed_two_sided_scan_leaves_no_temporary_file (void)
{
  int scanning[2];
  char byte;
  pid_t child;

  if (pipe (scanning) < 0 || (child = fork ()) < 0)
    abort ();
  if (child == 0)
    {
      prctl (PR_SET_PDEATHSIG, SIGKILL);
      if (!open_two_sided_scanner ())
        _exit (1);
      usb.hang_command = AVISION_SCSI_READ;
      if (sane_start (opened) != SANE_STATUS_GOOD)
        _exit (1);
      wait_until_hanging ();
      if (write (scanning[1], "", 1) == 1)
        pause ();
      _exit (1);
    }
  close (scanning[1]);
  CHECK_EQ (read (scanning[0], &byte, 1), 1);
  close (scanning[0]);
  kill (child, SIGKILL);
  waitpid (child, NULL, 0);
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
  { "two_sided_scanner_scans_both_sides_without_tmp",
    two_sided_scanner_scans_both_sides_without_tmp },
  { "every_kind_that_needs_a_temporary_file_opens_without_tmp",
    every_kind_that_needs_a_temporary_file_opens_without_tmp },
  { "scanner_that_gets_no_temporary_file_is_closed_again",
    scanner_that_gets_no_temporary_file_is_closed_again },
  { "film_scanner_that_fails_to_calibrate_is_closed_again",
    film_scanner_that_fails_to_calibrate_is_closed_again },
  { "cancelled_two_sided_scan_leaves_no_temporary_file",
    cancelled_two_sided_scan_leaves_no_temporary_file },
  { "killed_two_sided_scan_leaves_no_temporary_file",
    killed_two_sided_scan_leaves_no_temporary_file },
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
  if (!mkdtemp (temp_dir) || setenv ("TMPDIR", temp_dir, 1) != 0)
    abort ();

  for (i = 0; i < sizeof tests / sizeof tests[0]; i++)
    if (argc < 2 || strcmp (argv[1], tests[i].name) == 0)
      {
        int before = failures;
        alarm (10);
        tests[i].run ();
        CHECK_EQ (files_in_temp_dir (), 0);
        printf ("%s %s\n", failures == before ? "PASS" : "FAIL",
                tests[i].name);
        ran++;
      }
  rmdir (temp_dir);
  if (ran == 0)
    {
      fprintf (stderr, "no test called %s\n", argv[1]);
      return 2;
    }
  return failures ? 1 : 0;
}
