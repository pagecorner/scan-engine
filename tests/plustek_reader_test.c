/* scan-engine
   Copyright (C) 2026 Petar Popov

   Host test of how the plustek backend ends its reader thread.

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
   makes.  Run one test by name, or all with no argument.  */

#define _GNU_SOURCE
#include <poll.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>

#include "plustek.c"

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

static void
wait_a_millisecond (void)
{
  __real_usleep (1000);
}

/* Where the reader is held until the scan has been cancelled.  */
static enum place
{
  NOWHERE,
  IN_THE_CALIBRATION, /* its first transfer of image data */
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

#define VERSION_REGISTER 0x69
#define COMMAND_REGISTER 0x07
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
  int polls_to_arrival; /* of the command register, until the carriage is there */
  int runs;             /* SCAN commands so far */
  size_t image_bytes;   /* sent since the last one */
  int lamp_is_cold;     /* and changes from run to run */
  int page_fails;       /* it sends no image data, but for the calibration */
  /* the read in progress */
  int address, increment;
} chip;

SANE_Status __wrap_sanei_usb_find_devices (SANE_Int, SANE_Int,
                                           SANE_Status (*) (SANE_String_Const));
SANE_Status __wrap_sanei_usb_open (SANE_String_Const, SANE_Int *);
void __wrap_sanei_usb_close (SANE_Int);
SANE_Status __wrap_sanei_usb_get_vendor_product (SANE_Int, SANE_Word *,
                                                 SANE_Word *);
SANE_Status __wrap_sanei_usb_write_bulk (SANE_Int, const SANE_Byte *,
                                         size_t *);
SANE_Status __wrap_sanei_usb_read_bulk (SANE_Int, SANE_Byte *, size_t *);

SANE_Status
__wrap_sanei_usb_find_devices (SANE_Int vendor, SANE_Int product,
                               SANE_Status (*found) (SANE_String_Const))
{
  return vendor == chip.vendor && product == chip.product
           ? found ("stub") : SANE_STATUS_GOOD;
}

SANE_Status
__wrap_sanei_usb_open (SANE_String_Const name, SANE_Int *dn)
{
  if (strcmp (name, "stub") != 0 || chip.open_count > 0)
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

static void
write_register (int address, SANE_Byte value)
{
  chip.registers[address] = value;
  if (address != COMMAND_REGISTER)
    return;
  if (value == GO_HOME || value == GO_FORWARD || value == GO_BACKWARD)
    chip.polls_to_arrival = 2; /* the first one checks the command itself */
  if (value == GO_FORWARD || value == SCAN)
    chip.at_home = 0;
  if (value == SCAN)
    {
      chip.runs++;
      chip.image_bytes = 0;
    }
}

static SANE_Byte
read_register (int address)
{
  SANE_Byte *command = &chip.registers[COMMAND_REGISTER];

  switch (address)
    {
    case 0x00: /* image data, bright enough for a white strip */
      return (SANE_Byte) (0x80 + chip.image_bytes++ % 101
                          + (chip.lamp_is_cold && chip.runs % 2 ? 20 : 0));
    case 0x01: /* how much image data there is */
      return *command == SCAN ? 100 : 0;
    case 0x02: /* the home sensor */
      return (SANE_Byte) chip.at_home;
    case COMMAND_REGISTER:
      if (*command != 0 && *command != SCAN && chip.polls_to_arrival-- == 0)
        {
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
  chip.address = buffer[1];
  chip.increment = buffer[0] >> 1;
  if (!(buffer[0] & 1))
    for (i = 4; i < *size; i++, chip.address += chip.increment)
      write_register (chip.address, buffer[i]);
  return SANE_STATUS_GOOD;
}

SANE_Status
__wrap_sanei_usb_read_bulk (SANE_Int dn, SANE_Byte *buffer, size_t *size)
{
  int image = chip.address == 0;
  int page = scanner && (scanner->hw->scanning.dwFlag & SCANFLAG_Scanning) != 0;
  size_t i;

  (void) dn;
  if (image && hold == (page ? IN_THE_PAGE : IN_THE_CALIBRATION))
    hold_the_reader ();
  if (image && page && chip.page_fails)
    return SANE_STATUS_IO_ERROR;
  for (i = 0; i < *size; i++, chip.address += chip.increment)
    buffer[i] = read_register (chip.address);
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
#define PERFECTION_1260 0x04b8, 0x011d /* a lamp */

static int descriptors_before; /* the page */

static void
set_option (int option, void *value)
{
  CHECK_EQ (sane_control_option (scanner, option, SANE_ACTION_SET_VALUE, value,
                                 NULL),
            SANE_STATUS_GOOD);
}

/* Opens the scanner of plustek's device list with these USB ids, for a gray
   page that is larger than a pipe.  */
static void
open_scanner (SANE_Word vendor, SANE_Word product)
{
  const SANE_Device **devices;
  SANE_Handle handle;
  SANE_Word resolution = 150;

  memset (&chip, 0, sizeof chip);
  chip.vendor = vendor;
  chip.product = product;
  chip.at_home = 1;
  if (sane_init (NULL, NULL) != SANE_STATUS_GOOD
      || sane_get_devices (&devices, SANE_TRUE) != SANE_STATUS_GOOD
      || !devices[0]
      || sane_open (devices[0]->name, &handle) != SANE_STATUS_GOOD)
    {
      fprintf (stderr, "cannot open the scanner\n");
      exit (1);
    }
  scanner = handle;
  set_option (OPT_MODE, SANE_VALUE_SCAN_MODE_GRAY);
  set_option (OPT_RESOLUTION, &resolution);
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

static SANE_Byte page[1000000]; /* the last one that scan_page read */

/* Scans a page to its end.  Returns the status that ended it, and in *BYTES how
   many bytes came before it.  */
static SANE_Status
scan_page (size_t *bytes)
{
  SANE_Status status = sane_start (scanner);
  SANE_Int length = 0;

  for (*bytes = 0; status == SANE_STATUS_GOOD; *bytes += (size_t) length)
    status = sane_read (scanner, page + *bytes, (SANE_Int) (sizeof page - *bytes),
                        &length);
  return status;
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
  static SANE_Byte first[sizeof page];
  size_t first_bytes, bytes;
  SANE_Parameters params;
  enum place place;

  open_scanner (LIDE_20);
  CHECK_EQ (scan_page (&first_bytes), SANE_STATUS_EOF);
  memcpy (first, page, first_bytes);
  sane_get_parameters (scanner, &params);
  CHECK_EQ (first_bytes, params.lines * params.bytes_per_line);
  for (place = IN_THE_CALIBRATION; place <= AT_THE_FULL_PIPE; place++)
    {
      if (place == WHILE_THE_LAMP_WARMS_UP)
        continue; /* this scanner has none */
      for (reader_ends_late = 0; reader_ends_late < 2; reader_ends_late++)
        {
          cancel_at (place);
          CHECK_EQ (scan_page (&bytes), SANE_STATUS_EOF);
          CHECK_EQ (bytes, first_bytes);
          CHECK_EQ (memcmp (page, first, first_bytes), 0);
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
  chip.page_fails = reader_ends_late = 1;
  CHECK_EQ (scan_page (&bytes), SANE_STATUS_IO_ERROR);
  CHECK_EQ (bytes, 0);
  sane_cancel (scanner);
  check_reader_is_gone ();
  chip.page_fails = reader_ends_late = 0;
  CHECK_EQ (scan_page (&bytes), SANE_STATUS_EOF);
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
  { "reading_on_after_a_cancel_says_cancelled",
    reading_on_after_a_cancel_says_cancelled },
};

static atomic_int seconds_left;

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
  seconds_left = 10;
  if (pthread_create (&watchdog, NULL, watch, NULL) != 0)
    abort ();

  for (i = 0; i < sizeof tests / sizeof tests[0]; i++)
    if (argc < 2 || strcmp (argv[1], tests[i].name) == 0)
      {
        int before = failures;
        seconds_left = 10;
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
