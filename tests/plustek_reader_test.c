/* scan-engine
   Copyright (C) 2026 Petar Popov

   Host test of how the plustek backend ends its reader thread and a page, and
   of the Scan Jobs that one Engine process makes with it.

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

/* Host test of the plustek backend without a scanner: the real code, compiled
   in from plustek.c, with the real sanei_lm983x and sanei_thread under it.
   The linker replaces the sanei_usb functions that reach a scanner by a stub,
   which stands for the LM983x chip that these scanners are built on: its
   registers, a carriage that arrives where it is sent, and image data without
   end (tests/CMakeLists.txt).  The stub is no scanner: it says what the
   backend needs to get on, not what a real one answers.

   Every test opens a scanner of plustek's device list by the calls a frontend
   makes; those of several Scan Jobs, last in the table, make them through the
   Engine.  Run one test by name, or all with no argument.  */

#define _GNU_SOURCE
#include <poll.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>

#include "plustek.c"

#include "engine.h"

static int failures;

static atomic_int seconds_left; /* until the run is taken to hang */

static void
give_the_next_scans_time (void)
{
  seconds_left = 10;
}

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

/* ---- libc: time, threads and descriptors ------------------------------------------------- */

int __real_pthread_create (pthread_t *, const pthread_attr_t *,
                           void *(*) (void *), void *);
int __wrap_pthread_create (pthread_t *, const pthread_attr_t *,
                           void *(*) (void *), void *);
int __real_usleep (useconds_t);
int __wrap_usleep (useconds_t);
unsigned __wrap_sleep (unsigned);
int __real_pipe (int *);
int __wrap_pipe (int *);
int __real_close (int);
int __wrap_close (int);
int __real_fstat (int, struct stat *);
int __wrap_fstat (int, struct stat *);
int __real_gettimeofday (struct timeval *, void *);
int __wrap_gettimeofday (struct timeval *, void *);

static void
wait_a_millisecond (void)
{
  __real_usleep (1000);
}

/* Where the reader is held until the scan has been cancelled.  */
static enum place
{
  NOWHERE,
  IN_THE_CALIBRATION, /* its first transfer of image data, or a later one */
  WHILE_THE_LAMP_WARMS_UP,
  IN_THE_PAGE, /* its first transfer of image data */
  AT_THE_FULL_PIPE /* which holds it by itself */
} hold;
static atomic_int held;

static void
hold_the_reader (void)
{
  for (held = 1; !usb_IsEscPressed ();)
    wait_a_millisecond ();
}

/* The stub needs no time to move.  */
int
__wrap_usleep (useconds_t microseconds)
{
  (void) microseconds;
  return 0;
}

/* As long as every transfer succeeds, the reader sleeps for whole seconds only
   while the lamp is not stable.  */
unsigned
__wrap_sleep (unsigned seconds)
{
  (void) seconds;
  if (hold == WHILE_THE_LAMP_WARMS_UP)
    hold_the_reader ();
  return 0;
}

/* What the backend would have waited for the scanner.  The test takes no such time.  */
static atomic_int seconds_spared;

int
__wrap_gettimeofday (struct timeval *time, void *zone)
{
  int result = __real_gettimeofday (time, zone);

  time->tv_sec += seconds_spared;
  return result;
}

/* A thread that begins late, as on a busy phone: only once the scan has been
   cancelled.  */
static int threads_begin_late;
static struct
{
  void *(*run) (void *);
  void *argument;
} late_thread;

static void *
begin_late (void *unused)
{
  (void) unused;
  while (!usb_IsEscPressed ())
    wait_a_millisecond ();
  return late_thread.run (late_thread.argument);
}

int
__wrap_pthread_create (pthread_t *thread, const pthread_attr_t *attributes,
                       void *(*run) (void *), void *argument)
{
  if (!threads_begin_late)
    return __real_pthread_create (thread, attributes, run, argument);
  late_thread.run = run;
  late_thread.argument = argument;
  return __real_pthread_create (thread, attributes, begin_late, NULL);
}

/* The two ends of the page's pipe.  Each is to be closed once: by a second
   close another thread could lose a descriptor of its own.  */
static int pipe_ends[2];
static atomic_int closes[2];
static int reader_ends_late; /* a while after it has closed its end */

int
__wrap_pipe (int *fds)
{
  int result = __real_pipe (fds);

  memcpy (pipe_ends, fds, sizeof pipe_ends);
  closes[0] = closes[1] = 0;
  return result;
}

int
__wrap_close (int fd)
{
  int i, result;

  for (i = 0; i < 2; i++)
    if (fd == pipe_ends[i])
      closes[i]++;
  result = __real_close (fd);
  if (reader_ends_late && fd == pipe_ends[1])
    __real_usleep (50 * 1000);
  return result;
}

static int nodes_are_hidden; /* the system does not tell what a descriptor leads to */

int
__wrap_fstat (int fd, struct stat *status)
{
  if (!nodes_are_hidden)
    return __real_fstat (fd, status);
  errno = EACCES;
  return -1;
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

static Plustek_Scanner *scanner;

#define MISC_IO_REGISTER 0x59
#define VERSION_REGISTER 0x69
#define COMMAND_REGISTER 0x07
#define PAPER_SENSOR 0x08 /* of the sheet-fed scanner below: an input of its misc I/O */
#define RESOLUTION_REGISTER 0x09
#define LIGHT_REGISTER 0x29 /* 0 for off */
#define STEPS_REGISTER 0x4a
#define GO_ON 1 /* until it is stopped, which feeds the sheet out */
#define GO_HOME 2
#define SCAN 3
#define GO_FORWARD 5
#define GO_BACKWARD 6

static struct
{
  SANE_Word vendor, product;
  int open_count;
  SANE_Byte registers[0x80];
  int at_home;
  int position, destination; /* of the carriage, in steps of its motor from home */
  enum { HAS_A_GLASS, HAS_NO_SHEET, HAS_A_SHEET } paper;
  int polls_to_arrival; /* of the command register, until the carriage is there */
  int runs;             /* SCAN commands so far */
  size_t image_bytes;   /* sent since the last one */
  int lamp_is_cold;     /* and changes from run to run */
  size_t longest_read;  /* that it answers with so many bytes; 0 for no limit */
  int late_answers;     /* says so many times that it has no image data yet */
  int page_reads;       /* of the page's image data, asked for so far */
  int first_to_fail, last_to_fail; /* of them; their data is lost */
  int last_answered;    /* of the page's reads, before the chip falls silent */
  int calibration_reads; /* of image data of the calibration, asked for since the count began */
  int counts_register_reads; /* and of its registers */
  int first_calibration_read_to_fail, last_calibration_read_to_fail; /* of them */
  int calibration_read_to_hold; /* the first of them that waits for a cancel */
  int looks_before_silence; /* at the paper sensor without a sheet; 0 for no limit */
  int is_silent;        /* no transfer succeeds, each within its time limit */
  int set_up_fails;     /* it does not take the page's settings */
  int failed_transfers;
  int writes;           /* of registers, so far */
  int answers;          /* to how much it has, since the last SCAN command */
  /* the read in progress */
  int address, increment;
} chip;

void __wrap_sanei_usb_init (void);
void __wrap_sanei_usb_set_android_fd (int);
void __wrap_sanei_usb_scan_devices (void);
SANE_Status __wrap_sanei_usb_find_devices (SANE_Int, SANE_Int,
                                           SANE_Status (*) (SANE_String_Const));
SANE_Status __wrap_sanei_usb_open (SANE_String_Const, SANE_Int *);
void __wrap_sanei_usb_close (SANE_Int);
SANE_Status __wrap_sanei_usb_get_vendor_product (SANE_Int, SANE_Word *,
                                                 SANE_Word *);
SANE_Status __wrap_sanei_usb_write_bulk (SANE_Int, const SANE_Byte *,
                                         size_t *);
SANE_Status __wrap_sanei_usb_read_bulk (SANE_Int, SANE_Byte *, size_t *);

/* What sanei_usb calls the scanner: "stub", or in a Scan Job of the Engine a name
   with the number of its descriptor.  Empty while it has none.  As in sanei_usb,
   only a scan after that finds the scanner.  */
static char device_name[40];
static int device_is_found;

void
__wrap_sanei_usb_set_android_fd (int fd)
{
  device_name[0] = '\0';
  device_is_found = 0;
  if (fd >= 0)
    snprintf (device_name, sizeof device_name, "libusb:android:%d", fd);
}

void
__wrap_sanei_usb_scan_devices (void)
{
  device_is_found = device_name[0] != '\0';
}

void
__wrap_sanei_usb_init (void)
{
  __wrap_sanei_usb_scan_devices ();
}

SANE_Status
__wrap_sanei_usb_find_devices (SANE_Int vendor, SANE_Int product,
                               SANE_Status (*found) (SANE_String_Const))
{
  return vendor == chip.vendor && product == chip.product && device_is_found
           ? found (device_name) : SANE_STATUS_GOOD;
}

SANE_Status
__wrap_sanei_usb_open (SANE_String_Const name, SANE_Int *dn)
{
  if (!device_is_found || strcmp (name, device_name) != 0 || chip.open_count > 0)
    return SANE_STATUS_INVAL; /* as sanei_usb_open */
  chip.open_count++;
  *dn = 0;
  return SANE_STATUS_GOOD;
}

void
__wrap_sanei_usb_close (SANE_Int dn)
{
  if (dn >= 0) /* as sanei_usb_close */
    chip.open_count--;
}

SANE_Status
__wrap_sanei_usb_get_vendor_product (SANE_Int dn, SANE_Word *vendor,
                                     SANE_Word *product)
{
  (void) dn;
  *vendor = chip.vendor;
  *product = chip.product;
  return SANE_STATUS_GOOD;
}

static int
moves_the_carriage (int command)
{
  return command == GO_HOME || command == GO_FORWARD || command == GO_BACKWARD;
}

static void
write_register (int address, SANE_Byte value)
{
  int steps, before = chip.registers[address];

  chip.registers[address] = value;
  chip.writes++;
  if (address != COMMAND_REGISTER)
    return;
  if (moves_the_carriage (before)) /* and has not arrived */
    chip.position = (chip.position + chip.destination) / 2;
  if (moves_the_carriage (value))
    {
      chip.polls_to_arrival = 2; /* the first one checks the command itself */
      steps = chip.registers[STEPS_REGISTER] << 8 | chip.registers[STEPS_REGISTER + 1];
      chip.destination = value == GO_HOME ? 0
                         : chip.position + (value == GO_FORWARD ? steps : -steps);
    }
  if (value == GO_FORWARD || value == SCAN)
    chip.at_home = 0;
  if (value == GO_ON && chip.paper == HAS_A_SHEET)
    chip.paper = HAS_NO_SHEET;
  if (value == SCAN)
    {
      chip.runs++;
      chip.image_bytes = 0;
      chip.page_reads = chip.answers = 0;
    }
}

/* What the chip is asked for now is image data of the page, not of the
   calibration.  */
static int
reads_the_page (void)
{
  return chip.address == 0 && scanner
         && (scanner->hw->scanning.dwFlag & SCANFLAG_Scanning) != 0;
}

/* The reader calibrates the scanner.  */
static int
calibrates (void)
{
  return scanner && scanner->scanning && !scanner->hw->scanning.fCalibrated;
}

/* Some models have a dark strip next to the white one, and leave their light on.  */
static int
stands_at_a_dark_strip (void)
{
  return calibrates () && scanner->hw->usbDev.pSource->DarkShadOrgY > 0
         && chip.position == scanner->hw->usbDev.pSource->DarkShadOrgY
                             * scanner->hw->usbDev.HwSetting.wMotorDpi / 300;
}

/* What the chip is asked for now is one of the calibration's reads that are counted.  */
static int
reads_for_the_calibration (void)
{
  return calibrates () && (chip.address == 0 || chip.counts_register_reads);
}

/* What the scanner has been sent for the page between its calibration and its image data:
   the settings, the corrections for each pixel, which the calibration gives, and last the
   place from which the page begins.  */
static struct
{
  size_t size;
  SANE_Byte bytes[100000];
} page_settings;

static void
note_page_settings (const SANE_Byte *buffer, size_t size)
{
  if (!scanner || !scanner->scanning || !scanner->hw->scanning.fCalibrated
      || (scanner->hw->scanning.dwFlag & SCANFLAG_Scanning) != 0)
    return;
  if (page_settings.size + size > sizeof page_settings.bytes)
    abort ();
  memcpy (page_settings.bytes + page_settings.size, buffer, size);
  page_settings.size += size;
  if (buffer[1] == COMMAND_REGISTER && buffer[4] == SCAN)
    {
      if (page_settings.size + sizeof chip.position > sizeof page_settings.bytes)
        abort ();
      memcpy (page_settings.bytes + page_settings.size, &chip.position, sizeof chip.position);
      page_settings.size += sizeof chip.position;
    }
}

/* A write to ADDRESS brings the settings of the page: they go out as one block
   when the calibration is over and the page has not begun.  */
static int
sets_the_page_up (int address, size_t size)
{
  return address == 0x08 && size > 4 + 1 && scanner
         && scanner->hw->scanning.fCalibrated
         && (scanner->hw->scanning.dwFlag & SCANFLAG_Scanning) == 0;
}

/* Whether the transfer that is under way fails, for FAILS or because the scanner
   is silent.  Counts it if so.  */
static int
transfer_fails (int fails)
{
  if (chip.is_silent)
    {
      fails = 1;
      seconds_spared += 30;
    }
  chip.failed_transfers += fails;
  return fails;
}

static SANE_Byte
read_register (int address)
{
  SANE_Byte *command = &chip.registers[COMMAND_REGISTER];

  switch (address)
    {
    case 0x00: /* image data, dark and other at each resolution, or bright enough for a
                  white strip and other at each place */
      if (chip.registers[LIGHT_REGISTER] == 0 || stands_at_a_dark_strip ())
        return chip.image_bytes++ % 2 ? chip.registers[RESOLUTION_REGISTER] : 2;
      return (SANE_Byte) (0x80 + chip.image_bytes++ % 101 + chip.position % 7
                          + (chip.lamp_is_cold && chip.runs % 2 ? 20 : 0));
    case 0x01: /* how much image data there is */
      return *command == SCAN && ++chip.answers > chip.late_answers ? 100 : 0;
    case 0x02: /* the sensors for home and, when sheets are fed, for paper */
      if (chip.paper == HAS_NO_SHEET)
        {
          seconds_spared++;
          if (chip.looks_before_silence > 0 && --chip.looks_before_silence == 0)
            chip.is_silent = 1;
        }
      return (SANE_Byte) (chip.at_home | (chip.paper == HAS_A_SHEET ? PAPER_SENSOR : 0));
    case COMMAND_REGISTER:
      if (*command != 0 && *command != SCAN && chip.polls_to_arrival-- == 0)
        {
          chip.position = chip.destination;
          chip.at_home = *command == GO_HOME;
          *command = 0;
        }
      return *command;
    case VERSION_REGISTER:
      return 4; /* LM9832 or LM9833 */
    default:
      return chip.registers[address];
    }
}

/* Every command begins with four bytes: 1 for a read or 0 for a write, and 2
   more when each byte belongs to the next register; the register; the length.
   The bytes to write follow in the same transfer.  */
SANE_Status
__wrap_sanei_usb_write_bulk (SANE_Int dn, const SANE_Byte *buffer,
                             size_t *size)
{
  size_t i;

  (void) dn;
  if (transfer_fails (chip.set_up_fails && sets_the_page_up (buffer[1], *size)))
    return SANE_STATUS_IO_ERROR;
  chip.address = buffer[1];
  chip.increment = buffer[0] >> 1;
  if (!(buffer[0] & 1))
    {
      note_page_settings (buffer, *size);
      for (i = 4; i < *size; i++, chip.address += chip.increment)
        write_register (chip.address, buffer[i]);
    }
  else if (reads_the_page ())
    chip.page_reads++;
  else if (reads_for_the_calibration ())
    chip.calibration_reads++;
  return SANE_STATUS_GOOD;
}

SANE_Status
__wrap_sanei_usb_read_bulk (SANE_Int dn, SANE_Byte *buffer, size_t *size)
{
  int page = reads_the_page ();
  size_t i;

  (void) dn;
  if (chip.address == 0 && hold == (page ? IN_THE_PAGE : IN_THE_CALIBRATION)
      && (page || chip.calibration_reads >= chip.calibration_read_to_hold))
    hold_the_reader ();
  if (transfer_fails ((page && chip.page_reads >= chip.first_to_fail
                       && chip.page_reads <= chip.last_to_fail)
                      || (reads_for_the_calibration ()
                          && chip.calibration_reads >= chip.first_calibration_read_to_fail
                          && chip.calibration_reads <= chip.last_calibration_read_to_fail)))
    {
      if (chip.address == 0)
        chip.image_bytes += *size;
      return SANE_STATUS_IO_ERROR;
    }
  if (chip.longest_read && *size > chip.longest_read)
    *size = chip.longest_read;
  for (i = 0; i < *size; i++, chip.address += chip.increment)
    buffer[i] = read_register (chip.address);
  if (page && chip.page_reads == chip.last_answered)
    chip.is_silent = 1;
  return SANE_STATUS_GOOD;
}

/* The carriage is at home, or has been sent there and not stopped since.  Says
   something only of a scan that has moved it.  */
static int
carriage_goes_home (void)
{
  return chip.at_home || chip.registers[COMMAND_REGISTER] == GO_HOME;
}

/* ---- a scanner ------------------------------------------------------------------ */

#define LIDE_20 0x04a9, 0x220d /* LEDs, which need no time to warm up */
#define LIDE_30 0x04a9, 0x220e /* and a dark strip to calibrate with */
#define PERFECTION_1260 0x04b8, 0x011d /* a lamp */
#define TRAVELSCAN_464 0x0a82, 0x4600 /* feeds sheets */

/* The device node that a descriptor of the scanner leads to.  As the system does,
   each attach makes a new one, whose inode number no earlier one had.  */
static int node = -1;

/* Attaches the scanner of plustek's device list with these USB ids, in place of the
   one before.  Its registers are as after it was switched on.  */
static void
attach_scanner (SANE_Word vendor, SANE_Word product)
{
  if (node >= 0)
    close (node);
  node = memfd_create ("scanner", 0);
  if (node < 0)
    abort ();
  memset (&chip, 0, sizeof chip);
  chip.vendor = vendor;
  chip.product = product;
  chip.at_home = 1;
}

static int descriptors_before; /* the page */

static void
set_option (int option, void *value)
{
  CHECK_EQ (sane_control_option (scanner, option, SANE_ACTION_SET_VALUE, value,
                                 NULL),
            SANE_STATUS_GOOD);
}

/* A gray page that is larger than a pipe.  */
static void
choose_page (void)
{
  SANE_Word resolution = 150;

  set_option (OPT_MODE, SANE_VALUE_SCAN_MODE_GRAY);
  set_option (OPT_RESOLUTION, &resolution);
}

/* Attaches the scanner with these USB ids and opens it, for such a page.  */
static void
open_scanner (SANE_Word vendor, SANE_Word product)
{
  const SANE_Device **devices;
  SANE_Handle handle;

  attach_scanner (vendor, product);
  strcpy (device_name, "stub");
  if (sane_init (NULL, NULL) != SANE_STATUS_GOOD
      || sane_get_devices (&devices, SANE_TRUE) != SANE_STATUS_GOOD
      || !devices[0]
      || sane_open (devices[0]->name, &handle) != SANE_STATUS_GOOD)
    {
      fprintf (stderr, "cannot open the scanner\n");
      exit (1);
    }
  scanner = handle;
  choose_page ();
  descriptors_before = open_descriptors ();
}

static void
close_scanner (void)
{
  sane_close (scanner);
  scanner = NULL;
  CHECK_EQ (open_descriptors (), descriptors_before);
  sane_exit ();
  CHECK_EQ (chip.open_count, 0);
}

/* Waits until the reader has filled the pipe and waits for room in it.  The
   pipe takes no whole number of rows, so its size does not tell.  */
static void
wait_until_the_pipe_is_full (void)
{
  struct pollfd write_end = { .fd = pipe_ends[1], .events = POLLOUT };
  int before = 0, bytes = 0, still = 0;

  while (still < 50)
    {
      wait_a_millisecond ();
      ioctl (pipe_ends[0], FIONREAD, &bytes);
      still = bytes == before && poll (&write_end, 1, 0) == 0 ? still + 1 : 0;
      before = bytes;
    }
}

/* The reader has ended, and both ends of its pipe are closed.  */
static void
check_reader_is_gone (void)
{
  CHECK_EQ (sanei_thread_is_valid (scanner->reader_pid), SANE_FALSE);
  CHECK_EQ (closes[0], 1);
  CHECK_EQ (closes[1], 1);
  CHECK_EQ (open_descriptors (), descriptors_before);
}

#define EVERY_LATER_ONE 1000000

/* The page's reads of image data fail from the FIRST to the LAST one, counted
   from 1, in this scan and in later ones.  Counts the failures anew.  */
static void
fail_reads (int first, int last)
{
  chip.first_to_fail = first;
  chip.last_to_fail = last;
  chip.failed_transfers = 0;
}

/* The same for the reads of the calibration, in the next scan.  */
static void
fail_calibration_reads (int first, int last)
{
  chip.calibration_reads = 0;
  chip.first_calibration_read_to_fail = first;
  chip.last_calibration_read_to_fail = last;
  chip.failed_transfers = 0;
}

/* The scanner works again.  */
static void
let_nothing_fail (void)
{
  fail_reads (0, 0);
  fail_calibration_reads (0, 0);
  chip.last_answered = chip.is_silent = chip.set_up_fails = 0;
}

static SANE_Byte page[1000000]; /* the last one that scan_page read */
static SANE_Parameters params;  /* and what the backend said of it */

/* Scans a page to its end.  Returns the status that ended it, and in *BYTES how
   many bytes came before it.  */
static SANE_Status
scan_page (size_t *bytes)
{
  SANE_Status status;
  SANE_Int length = 0;

  page_settings.size = 0; /* before the reader begins */
  status = sane_start (scanner);
  sane_get_parameters (scanner, &params);
  for (*bytes = 0; status == SANE_STATUS_GOOD; *bytes += (size_t) length)
    status = sane_read (scanner, page + *bytes, (SANE_Int) (sizeof page - *bytes),
                        &length);
  return status;
}

static SANE_Byte whole_page[sizeof page]; /* what a good scan gives */

/* Scans it.  */
static void
scan_whole_page (void)
{
  size_t bytes;

  CHECK_EQ (scan_page (&bytes), SANE_STATUS_EOF);
  CHECK_EQ (bytes, params.lines * params.bytes_per_line);
  memcpy (whole_page, page, bytes);
}

/* The next page gives the first ROWS rows of the whole one and no other, then
   STATUS.  */
static void
check_page_ends (int rows, SANE_Status status)
{
  size_t bytes;

  CHECK_EQ (scan_page (&bytes), status);
  CHECK_EQ (bytes, rows * params.bytes_per_line);
  CHECK_EQ (memcmp (page, whole_page, bytes), 0);
}

/* The next page ends with an error after the first ROWS rows of the whole one, and
   its reader is gone after the cancel with which a frontend answers it.  */
static void
check_page_fails_after (int rows)
{
  check_page_ends (rows, SANE_STATUS_IO_ERROR);
  sane_cancel (scanner);
  check_reader_is_gone ();
}

/* The next page is whole once the scanner works again.  */
static void
check_scanner_recovers (void)
{
  let_nothing_fail ();
  check_page_ends (params.lines, SANE_STATUS_EOF);
}

/* ---- tests ----------------------------------------------------------------------- */

/* Starts a scan and cancels it while the reader is held at PLACE.  */
static void
cancel_at (enum place place)
{
  hold = place;
  held = 0;
  CHECK_EQ (sane_start (scanner), SANE_STATUS_GOOD);
  if (place == AT_THE_FULL_PIPE)
    wait_until_the_pipe_is_full ();
  else
    while (!held)
      wait_a_millisecond ();
  sane_cancel (scanner);
  hold = NOWHERE;
  check_reader_is_gone ();
}

static void
cancel_ends_a_reader_that_waits_for_room_in_the_pipe (void)
{
  open_scanner (LIDE_20);
  cancel_at (AT_THE_FULL_PIPE);
  CHECK_EQ (carriage_goes_home (), 1);
  close_scanner ();
}

static void
cancel_ends_a_reader_in_a_usb_transfer (void)
{
  open_scanner (LIDE_20);
  cancel_at (IN_THE_PAGE);
  CHECK_EQ (carriage_goes_home (), 1);
  close_scanner ();
}

static void
cancel_ends_a_reader_that_calibrates (void)
{
  open_scanner (LIDE_20);
  cancel_at (IN_THE_CALIBRATION);
  close_scanner ();
}

static void
cancel_ends_a_reader_that_waits_for_the_lamp (void)
{
  open_scanner (PERFECTION_1260);
  chip.lamp_is_cold = 1;
  cancel_at (WHILE_THE_LAMP_WARMS_UP);
  close_scanner ();
}

/* Neither in a new process nor in one in which a reader has run: that leaves a
   handler for the signal by which a cancel stops the reader.  */
static void
cancel_before_the_reader_has_begun_is_not_lost (void)
{
  size_t bytes;
  int reader_has_run;

  open_scanner (LIDE_20);
  for (reader_has_run = 0; reader_has_run < 2; reader_has_run++)
    {
      threads_begin_late = 1;
      CHECK_EQ (sane_start (scanner), SANE_STATUS_GOOD);
      threads_begin_late = 0;
      sane_cancel (scanner);
      check_reader_is_gone ();
      CHECK_EQ (scan_page (&bytes), SANE_STATUS_EOF);
    }
  close_scanner ();
}

/* It gives the same page as a scan that none was cancelled before, whether that
   one was cancelled in the calibration, in the page or at the full pipe, and
   however long the reader takes to end after its last row.  */
static void
scan_after_a_cancelled_one_is_whole (void)
{
  enum place place;

  open_scanner (LIDE_20);
  scan_whole_page ();
  for (place = IN_THE_CALIBRATION; place <= AT_THE_FULL_PIPE; place++)
    {
      if (place == WHILE_THE_LAMP_WARMS_UP)
        continue; /* this scanner has none */
      for (reader_ends_late = 0; reader_ends_late < 2; reader_ends_late++)
        {
          cancel_at (place);
          check_page_ends (params.lines, SANE_STATUS_EOF);
          check_reader_is_gone ();
        }
      reader_ends_late = 0;
    }
  close_scanner ();
}

/* A failure is told, however long the reader takes to end after it, and the
   cancel that a frontend answers it with finds no reader.  */
static void
page_that_fails_ends_with_its_status (void)
{
  size_t bytes;

  open_scanner (LIDE_20);
  fail_reads (1, EVERY_LATER_ONE);
  reader_ends_late = 1;
  CHECK_EQ (scan_page (&bytes), SANE_STATUS_IO_ERROR);
  CHECK_EQ (bytes, 0);
  sane_cancel (scanner);
  check_reader_is_gone ();
  let_nothing_fail ();
  reader_ends_late = 0;
  CHECK_EQ (scan_page (&bytes), SANE_STATUS_EOF);
  close_scanner ();
}

/* One read fails and the next ones do not, as when the bus stalls for a while:
   each read of the page in turn, the last one too.  The first ones, WITHOUT_ROWS
   of them, bring rows that are not in the page, each later one 32 that are.  The
   carriage goes home, and the next page is whole again.  */
static void
fail_each_read_in_turn (int without_rows)
{
  int reads, n;

  scan_whole_page ();
  reads = chip.page_reads;
  CHECK_EQ (reads, without_rows + (params.lines + 31) / 32);
  for (n = 1; n <= reads; n++)
    {
      fail_reads (n, n);
      check_page_fails_after (n <= without_rows ? 0
                                                : (n - without_rows - 1) * 32);
      CHECK_EQ (chip.page_reads, n);
      CHECK_EQ (carriage_goes_home (), 1);
      check_scanner_recovers ();
    }
}

static void
page_ends_with_an_error_at_the_first_read_that_fails (void)
{
  open_scanner (LIDE_20);
  fail_each_read_in_turn (1); /* 3 rows to skip */
  close_scanner ();
}

/* The scanner takes the colours of a row at three places, so the first rows have
   only some of them and are discarded: at this resolution a whole read.  */
static void
colour_page_ends_with_an_error_at_the_first_read_that_fails (void)
{
  SANE_Word resolution = 2400, width = SANE_FIX (5), height = SANE_FIX (1.5);

  open_scanner (PERFECTION_1260);
  set_option (OPT_MODE, SANE_VALUE_SCAN_MODE_COLOR);
  set_option (OPT_RESOLUTION, &resolution);
  set_option (OPT_BR_X, &width);
  set_option (OPT_BR_Y, &height);
  fail_each_read_in_turn (2 + 1); /* 48 rows to skip, 32 to discard */
  close_scanner ();
}

/* A read may bring less than was asked for, and the first one may have to wait:
   neither is a failure.  */
static void
page_is_whole_however_short_or_late_its_reads_are (void)
{
  open_scanner (LIDE_20);
  scan_whole_page ();
  chip.longest_read = 997;
  chip.late_answers = 100;
  check_page_ends (params.lines, SANE_STATUS_EOF);
  close_scanner ();
}

/* At this resolution the scanner takes three rows for two of the page, and it may
   have one to spare in the end.  Here that one comes with a read of its own.  */
static void
page_is_whole_when_a_read_fails_after_its_last_row (void)
{
  SANE_Word resolution = 50, height = SANE_FIX (22);
  int reads;

  open_scanner (LIDE_20);
  set_option (OPT_RESOLUTION, &resolution);
  set_option (OPT_BR_Y, &height);
  scan_whole_page ();
  CHECK_EQ (params.lines, 43); /* takes 64 rows: two reads */
  reads = chip.page_reads;
  CHECK_EQ (reads, 1 + 2 + 1);
  fail_reads (reads, reads);
  check_page_ends (params.lines, SANE_STATUS_EOF);
  CHECK_EQ (chip.failed_transfers, 1);
  close_scanner ();
}

/* A scanner that sends no more image data costs one transfer that runs into its
   time limit, not one for each read that is left.  */
static void
page_ends_within_one_usb_time_limit_of_a_read_that_fails (void)
{
  open_scanner (LIDE_20);
  scan_whole_page ();
  fail_reads (7, EVERY_LATER_ONE);
  check_page_fails_after (5 * 32);
  CHECK_EQ (chip.failed_transfers, 1);
  check_scanner_recovers ();
  close_scanner ();
}

/* One that answers nothing at all costs a few more, however much of the page is
   left: at most seven with which the backend tries to stop the scanner and to send
   the carriage home, and one for a setting that the last read has of its own.  */
static void
page_ends_when_the_scanner_falls_silent (void)
{
  int reads, n, most;

  open_scanner (LIDE_20);
  scan_whole_page ();
  reads = chip.page_reads;
  for (n = 1; n < reads; n++)
    {
      fail_reads (0, 0);
      chip.last_answered = n;
      check_page_fails_after ((n - 1) * 32);
      most = 1 + 7 + (n + 1 == reads);
      if (chip.failed_transfers > most)
        CHECK_EQ (chip.failed_transfers, most);
      check_scanner_recovers ();
    }
  close_scanner ();
}

/* The reader has no image to read then.  */
static void
page_that_cannot_be_set_up_ends_with_an_error (void)
{
  open_scanner (LIDE_20);
  scan_whole_page ();
  fail_reads (0, 0);
  chip.set_up_fails = 1;
  check_page_fails_after (0);
  CHECK_EQ (chip.failed_transfers, 1);
  check_scanner_recovers ();
  close_scanner ();
}

/* Each read of image data of the calibration in turn, of a scanner with LEDs and of one
   with a lamp.  The backend measures the speed of USB at the first scan only, so the
   reads of that test are not among them.  */
static void
page_ends_with_an_error_when_a_read_of_its_calibration_fails (void)
{
  static const SANE_Word scanners[][2] = { { LIDE_20 }, { PERFECTION_1260 } };
  size_t i;
  int reads, n;

  for (i = 0; i < 2; i++)
    {
      open_scanner (scanners[i][0], scanners[i][1]);
      scan_whole_page ();
      fail_calibration_reads (0, 0);
      check_page_ends (params.lines, SANE_STATUS_EOF);
      reads = chip.calibration_reads;
      CHECK_EQ (reads > 0, 1);
      for (n = 1; n <= reads; n++)
        {
          fail_calibration_reads (n, n);
          check_page_fails_after (0);
          CHECK_EQ (chip.failed_transfers, 1);
          check_scanner_recovers ();
        }
      close_scanner ();
    }
}

/* As in the first scan after the backend has found the scanner.  */
static void
measure_the_speed_of_usb_anew (void)
{
  scanner->hw->transferRate = DEFAULT_RATE;
}

/* A page that ended with STATUS after so many BYTES is whole, and the scanner was sent the
   GOOD_SETTINGS for it.  READ is the one that failed, for the message.  */
static void
check_page_is_as_good (int read, SANE_Status status, size_t bytes,
                       const SANE_Byte *good_settings, size_t good_size)
{
  int before = failures;

  CHECK_EQ (status, SANE_STATUS_EOF);
  CHECK_EQ (bytes, params.lines * params.bytes_per_line);
  CHECK_EQ (page_settings.size, good_size);
  CHECK_EQ (memcmp (page_settings.bytes, good_settings, good_size) == 0, 1);
  if (failures > before)
    fprintf (stderr, "after read %d of the calibration failed\n", read);
}

/* As a scan leaves it that ended in its calibration.  */
static void
leave_the_carriage_out (void)
{
  chip.at_home = 0;
  chip.position = 100;
}

/* Each read of the calibration in turn, of image data or of a register.  Either the page
   ends with an error before its first row, or it is whole and the scanner has been set up
   for it as for any other page.  So it is for the page after that one.  */
static void
fail_each_read_of_the_calibration_in_turn (SANE_Word vendor, SANE_Word product)
{
  static SANE_Byte good_settings[sizeof page_settings.bytes];
  SANE_Word height = SANE_FIX (5);
  size_t good_size, bytes;
  int reads, n;
  SANE_Status status;

  open_scanner (vendor, product);
  set_option (OPT_BR_Y, &height);
  chip.counts_register_reads = 1;
  scan_whole_page (); /* the first one after the open sets some registers in its own way */
  fail_calibration_reads (0, 0);
  measure_the_speed_of_usb_anew ();
  leave_the_carriage_out ();
  scan_whole_page ();
  reads = chip.calibration_reads;
  good_size = page_settings.size;
  memcpy (good_settings, page_settings.bytes, good_size);
  for (n = 1; n <= reads; n++)
    {
      give_the_next_scans_time ();
      measure_the_speed_of_usb_anew ();
      leave_the_carriage_out ();
      fail_calibration_reads (n, n);
      status = scan_page (&bytes);
      CHECK_EQ (chip.failed_transfers, 1);
      sane_cancel (scanner);
      if (status == SANE_STATUS_IO_ERROR)
        CHECK_EQ (bytes, 0);
      else
        check_page_is_as_good (n, status, bytes, good_settings, good_size);
      fail_calibration_reads (0, 0);
      status = scan_page (&bytes);
      check_page_is_as_good (n, status, bytes, good_settings, good_size);
    }
  close_scanner ();
}

static void
page_does_not_suffer_from_a_failed_read_of_a_calibration_with_leds (void)
{
  fail_each_read_of_the_calibration_in_turn (LIDE_20);
}

static void
page_does_not_suffer_from_a_failed_read_of_a_calibration_with_a_dark_strip (void)
{
  fail_each_read_of_the_calibration_in_turn (LIDE_30);
}

static void
page_does_not_suffer_from_a_failed_read_of_a_calibration_with_a_lamp (void)
{
  fail_each_read_of_the_calibration_in_turn (PERFECTION_1260);
}

/* A scanner that sends no more image data costs one transfer that runs into its time
   limit, and one more when it begins in the speed test, without which the scan goes on.  */
static void
calibration_ends_within_two_usb_time_limits_of_a_read_that_fails (void)
{
  int reads, n;

  open_scanner (LIDE_20);
  scan_whole_page ();
  reads = chip.calibration_reads;
  for (n = 1; n <= reads; n++)
    {
      measure_the_speed_of_usb_anew ();
      fail_calibration_reads (n, EVERY_LATER_ONE);
      check_page_fails_after (0);
      CHECK_EQ (chip.failed_transfers, n <= 3 ? 2 : 1);
      check_scanner_recovers ();
    }
  close_scanner ();
}

/* A calibration that is cancelled at a read of image data does not count as one that has
   failed there: each read in turn, those of the speed test too.  */
static void
cancel_at_any_read_of_the_calibration_says_cancelled (void)
{
  SANE_Byte buffer[1000];
  SANE_Int length;
  int reads, n;

  open_scanner (LIDE_20);
  scan_whole_page ();
  reads = chip.calibration_reads;
  for (n = 1; n <= reads; n++)
    {
      measure_the_speed_of_usb_anew ();
      chip.calibration_reads = 0;
      chip.calibration_read_to_hold = n;
      cancel_at (IN_THE_CALIBRATION);
      CHECK_EQ (chip.calibration_reads, n);
      CHECK_EQ (sane_read (scanner, buffer, sizeof buffer, &length), SANE_STATUS_CANCELLED);
      CHECK_EQ (length, 0);
      check_page_ends (params.lines, SANE_STATUS_EOF);
    }
  close_scanner ();
}

/* The backend waits for a sheet, then says that there is none.  With one the next page is
   whole.  */
static void
sheet_fed_scanner_without_a_sheet_says_so (void)
{
  size_t bytes;
  int again;

  open_scanner (TRAVELSCAN_464);
  for (again = 0; again < 2; again++)
    {
      chip.paper = HAS_NO_SHEET;
      CHECK_EQ (scan_page (&bytes), SANE_STATUS_NO_DOCS);
      CHECK_EQ (bytes, 0);
      sane_cancel (scanner);
      check_reader_is_gone ();
      chip.paper = HAS_A_SHEET;
      scan_whole_page ();
      CHECK_EQ (chip.paper, HAS_NO_SHEET);
    }
  chip.looks_before_silence = 9; /* then it does not say that there is none */
  check_page_fails_after (0);
  close_scanner ();
}

/* A frontend may ask for more after it has cancelled.  */
static void
reading_on_after_a_cancel_says_cancelled (void)
{
  SANE_Byte buffer[1000];
  SANE_Int length;
  int read_first;

  for (read_first = 0; read_first < 2; read_first++)
    {
      open_scanner (LIDE_20);
      CHECK_EQ (sane_start (scanner), SANE_STATUS_GOOD);
      if (read_first)
        CHECK_EQ (sane_read (scanner, buffer, sizeof buffer, &length),
                  SANE_STATUS_GOOD);
      sane_cancel (scanner);
      CHECK_EQ (sane_read (scanner, buffer, sizeof buffer, &length),
                SANE_STATUS_CANCELLED);
      CHECK_EQ (length, 0);
      check_reader_is_gone ();
      close_scanner ();
    }
}

/* ---- Scan Jobs of one Engine process ------------------------------------------------ */

/* Opens the scanner on a descriptor with this NUMBER, as the Engine is given a new
   one for each Scan Job.  */
static SANE_Status
open_on (int number, engine_handle **handle)
{
  if (dup2 (node, number) != number)
    abort ();
  return engine_open_usb ("plustek", number, handle);
}

static SANE_Byte opened_misc_io[3]; /* as check_scan_job's open left these registers */

/* A Scan Job on a descriptor with this NUMBER opens the scanner and gives a page with
   all its rows.  */
static void
check_scan_job (int number)
{
  engine_handle *handle;
  SANE_Status status = open_on (number, &handle);

  CHECK_EQ (status, SANE_STATUS_GOOD);
  if (status != SANE_STATUS_GOOD)
    return;
  memcpy (opened_misc_io, &chip.registers[MISC_IO_REGISTER], sizeof opened_misc_io);
  scanner = handle->sane;
  choose_page ();
  scan_whole_page ();
  scanner = NULL;
  engine_close (handle);
  CHECK_EQ (chip.open_count, 0);
}

/* A Scan Job with the scanner LIDE_20 after it has lost what it was set to.  The open
   has to set it up, with the misc I/O of its model in plustek's list.  Other registers do
   not tell: plustek computes some, at the first open, from parameters that it leaves
   undefined.  */
static void
check_scan_job_that_sets_lide_20_up (void)
{
  static const SANE_Byte misc_io[sizeof opened_misc_io] = { 0x66, 0x16, 0x91 };

  check_scan_job (40);
  CHECK_EQ (memcmp (opened_misc_io, misc_io, sizeof misc_io), 0);
}

/* The scanner does not answer when it is opened, as with a loose cable, and does so
   when the user tries again.  */
static void
scan_job_after_an_open_that_failed_gives_its_page (void)
{
  engine_handle *handle;

  attach_scanner (LIDE_20);
  chip.is_silent = 1;
  CHECK_EQ (open_on (40, &handle), SANE_STATUS_INVAL);
  chip.is_silent = 0;
  check_scan_job (40);
}

/* The number of descriptor changes, comes back and changes again.  The backend knows
   of the scanner once, however often that happens.  */
static void
scan_job_on_a_descriptor_of_another_number_gives_its_page (void)
{
  static const int numbers[] = { 40, 41, 40, 42, 41 };
  const SANE_Device **devices = NULL;
  size_t i;

  attach_scanner (LIDE_20);
  for (i = 0; i < sizeof numbers / sizeof numbers[0]; i++)
    {
      check_scan_job (numbers[i]);
      CHECK_EQ (sane_get_devices (&devices, SANE_TRUE), SANE_STATUS_GOOD);
      CHECK_EQ (devices && devices[0] && !devices[1], 1);
    }
}

/* The scanner is detached and attached again, between two Scan Jobs or, as with a loose
   cable, in the middle of a page, and its descriptor has the same number as before.  It
   is set up as in the first Scan Job of a process.  */
static void
scan_job_after_the_scanner_was_attached_again_sets_it_up_anew (void)
{
  engine_handle *handle;
  SANE_Status status;
  size_t bytes;

  attach_scanner (LIDE_20);
  check_scan_job_that_sets_lide_20_up ();

  attach_scanner (LIDE_20);
  check_scan_job_that_sets_lide_20_up ();

  status = open_on (40, &handle);
  CHECK_EQ (status, SANE_STATUS_GOOD);
  if (status != SANE_STATUS_GOOD)
    return;
  scanner = handle->sane;
  choose_page ();
  chip.last_answered = 2; /* of the page's reads */
  CHECK_EQ (scan_page (&bytes), SANE_STATUS_IO_ERROR);
  scanner = NULL;
  engine_close (handle);

  attach_scanner (LIDE_20);
  check_scan_job_that_sets_lide_20_up ();
}

/* The highest resolution that the scanner at the USB port offers.  */
static SANE_Word
highest_resolution (void)
{
  engine_handle *handle;
  SANE_Status status = open_on (40, &handle);
  SANE_Word highest;

  CHECK_EQ (status, SANE_STATUS_GOOD);
  if (status != SANE_STATUS_GOOD)
    return 0;
  highest = engine_get_option_descriptor (handle, OPT_RESOLUTION)->constraint.range->max;
  engine_close (handle);
  return highest;
}

/* A scanner of another model takes the place of the one before, and its descriptor has
   the same number.  */
static void
another_model_on_the_same_number_gets_its_own_options (void)
{
  attach_scanner (LIDE_20);
  CHECK_EQ (highest_resolution (), 1200);
  attach_scanner (LIDE_30);
  CHECK_EQ (highest_resolution (), 2400);
  check_scan_job (40);
  attach_scanner (LIDE_20);
  CHECK_EQ (highest_resolution (), 1200);
}

/* A page starts a timer that switches the lamp off later.  It has to end with what the
   backend knows of the scanner, also after a page that could not begin.  */
static void
lamp_timer_does_not_outlive_its_scanner (void)
{
  engine_handle *handle;

  attach_scanner (PERFECTION_1260);
  check_scan_job (40);
  chip.is_silent = 1;
  if (open_on (40, &handle) == SANE_STATUS_GOOD)
    {
      CHECK_EQ (sane_start (handle->sane), SANE_STATUS_IO_ERROR);
      engine_close (handle);
    }
  CHECK_EQ (open_on (41, &handle), SANE_STATUS_INVAL);
  CHECK_EQ (alarm (0), 0); /* the seconds that a timer had left */
}

/* The backend keeps what it has found out about the scanner while that stays attached,
   and does not set it up again: a lamp that is warm stays on.  */
static void
scan_job_on_a_scanner_that_stayed_attached_leaves_it_as_it_is (void)
{
  engine_handle *handle;
  SANE_Status status;

  attach_scanner (PERFECTION_1260);
  check_scan_job (40);
  chip.writes = 0;
  status = open_on (40, &handle);
  CHECK_EQ (status, SANE_STATUS_GOOD);
  CHECK_EQ (chip.writes, 0);
  if (status == SANE_STATUS_GOOD)
    engine_close (handle);
  check_scan_job (40);
}

/* When the system does not tell the node behind the descriptor of a Scan Job or of the one
   before it, the scanner may have been attached again in between.  Here it was not, so that
   the node would say that it stayed, but it has lost what it was set to.  */
static void
scan_job_that_cannot_tell_the_attach_sets_the_scanner_up_anew (void)
{
  int hidden_before, hidden_now;

  for (hidden_before = 0; hidden_before < 2; hidden_before++)
    for (hidden_now = !hidden_before; hidden_now < 2; hidden_now++)
      {
        attach_scanner (LIDE_20);
        nodes_are_hidden = hidden_before;
        check_scan_job (40);
        nodes_are_hidden = hidden_now;
        memset (chip.registers, 0, sizeof chip.registers);
        check_scan_job_that_sets_lide_20_up ();
      }
  nodes_are_hidden = 0;
}

static const struct
{
  const char *name;
  void (*run) (void);
} tests[] = {
  { "cancel_ends_a_reader_that_waits_for_room_in_the_pipe",
    cancel_ends_a_reader_that_waits_for_room_in_the_pipe },
  { "cancel_ends_a_reader_in_a_usb_transfer",
    cancel_ends_a_reader_in_a_usb_transfer },
  { "cancel_ends_a_reader_that_calibrates",
    cancel_ends_a_reader_that_calibrates },
  { "cancel_ends_a_reader_that_waits_for_the_lamp",
    cancel_ends_a_reader_that_waits_for_the_lamp },
  { "cancel_before_the_reader_has_begun_is_not_lost",
    cancel_before_the_reader_has_begun_is_not_lost },
  { "scan_after_a_cancelled_one_is_whole",
    scan_after_a_cancelled_one_is_whole },
  { "page_that_fails_ends_with_its_status",
    page_that_fails_ends_with_its_status },
  { "page_ends_with_an_error_at_the_first_read_that_fails",
    page_ends_with_an_error_at_the_first_read_that_fails },
  { "colour_page_ends_with_an_error_at_the_first_read_that_fails",
    colour_page_ends_with_an_error_at_the_first_read_that_fails },
  { "page_is_whole_however_short_or_late_its_reads_are",
    page_is_whole_however_short_or_late_its_reads_are },
  { "page_is_whole_when_a_read_fails_after_its_last_row",
    page_is_whole_when_a_read_fails_after_its_last_row },
  { "page_ends_within_one_usb_time_limit_of_a_read_that_fails",
    page_ends_within_one_usb_time_limit_of_a_read_that_fails },
  { "page_ends_when_the_scanner_falls_silent",
    page_ends_when_the_scanner_falls_silent },
  { "page_that_cannot_be_set_up_ends_with_an_error",
    page_that_cannot_be_set_up_ends_with_an_error },
  { "page_ends_with_an_error_when_a_read_of_its_calibration_fails",
    page_ends_with_an_error_when_a_read_of_its_calibration_fails },
  { "page_does_not_suffer_from_a_failed_read_of_a_calibration_with_leds",
    page_does_not_suffer_from_a_failed_read_of_a_calibration_with_leds },
  { "page_does_not_suffer_from_a_failed_read_of_a_calibration_with_a_dark_strip",
    page_does_not_suffer_from_a_failed_read_of_a_calibration_with_a_dark_strip },
  { "page_does_not_suffer_from_a_failed_read_of_a_calibration_with_a_lamp",
    page_does_not_suffer_from_a_failed_read_of_a_calibration_with_a_lamp },
  { "calibration_ends_within_two_usb_time_limits_of_a_read_that_fails",
    calibration_ends_within_two_usb_time_limits_of_a_read_that_fails },
  { "cancel_at_any_read_of_the_calibration_says_cancelled",
    cancel_at_any_read_of_the_calibration_says_cancelled },
  { "sheet_fed_scanner_without_a_sheet_says_so",
    sheet_fed_scanner_without_a_sheet_says_so },
  { "reading_on_after_a_cancel_says_cancelled",
    reading_on_after_a_cancel_says_cancelled },
  { "scan_job_after_an_open_that_failed_gives_its_page",
    scan_job_after_an_open_that_failed_gives_its_page },
  { "scan_job_on_a_descriptor_of_another_number_gives_its_page",
    scan_job_on_a_descriptor_of_another_number_gives_its_page },
  { "scan_job_after_the_scanner_was_attached_again_sets_it_up_anew",
    scan_job_after_the_scanner_was_attached_again_sets_it_up_anew },
  { "another_model_on_the_same_number_gets_its_own_options",
    another_model_on_the_same_number_gets_its_own_options },
  { "scan_job_that_cannot_tell_the_attach_sets_the_scanner_up_anew",
    scan_job_that_cannot_tell_the_attach_sets_the_scanner_up_anew },
  { "lamp_timer_does_not_outlive_its_scanner",
    lamp_timer_does_not_outlive_its_scanner },
  { "scan_job_on_a_scanner_that_stayed_attached_leaves_it_as_it_is",
    scan_job_on_a_scanner_that_stayed_attached_leaves_it_as_it_is },
};

/* Ends a run that hangs.  The backend uses the process's alarm itself.  */
static void *
watch (void *unused)
{
  (void) unused;
  while (seconds_left-- > 0)
    __real_usleep (1000 * 1000);
  fprintf (stderr, "hangs: a wait for the reader does not end\n");
  _exit (1);
}

int
main (int argc, char **argv)
{
  pthread_t watchdog;
  size_t i;
  int ran = 0;

  signal (SIGPIPE, SIG_IGN); /* as the Engine */
  give_the_next_scans_time ();
  if (pthread_create (&watchdog, NULL, watch, NULL) != 0)
    abort ();

  for (i = 0; i < sizeof tests / sizeof tests[0]; i++)
    if (argc < 2 || strcmp (argv[1], tests[i].name) == 0)
      {
        int before = failures;
        give_the_next_scans_time ();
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
