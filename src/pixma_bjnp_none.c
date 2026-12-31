/* scan-engine
   Copyright (C) 2026 Petar Popov

   pixma without its network half: pixma_bjnp.c finds and drives scanners on
   the network, and sane_open searches for them each time, for a scanner on USB
   too.  The Engine opens USB scanners only.  Here the search finds nothing, so
   pixma never opens a scanner through the functions below.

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

#include "pixma_bjnp.h"

void
sanei_bjnp_init (void)
{
}

SANE_Status
sanei_bjnp_find_devices (const char **conf_devices,
                         SANE_Status (*attach_bjnp)
                           (SANE_String_Const devname,
                            SANE_String_Const serial,
                            const struct pixma_config_t *cfg),
                         const struct pixma_config_t *const pixma_devices[])
{
  (void) conf_devices;
  (void) attach_bjnp;
  (void) pixma_devices;
  return SANE_STATUS_GOOD;
}

SANE_Status
sanei_bjnp_open (SANE_String_Const devname, SANE_Int *dn)
{
  (void) devname;
  *dn = -1;
  return SANE_STATUS_INVAL;
}

void
sanei_bjnp_close (SANE_Int dn)
{
  (void) dn;
}

SANE_Status
sanei_bjnp_activate (SANE_Int dn)
{
  (void) dn;
  return SANE_STATUS_INVAL;
}

SANE_Status
sanei_bjnp_deactivate (SANE_Int dn)
{
  (void) dn;
  return SANE_STATUS_INVAL;
}

void
sanei_bjnp_set_timeout (SANE_Int devno, SANE_Int timeout)
{
  (void) devno;
  (void) timeout;
}

SANE_Status
sanei_bjnp_read_bulk (SANE_Int dn, SANE_Byte *buffer, size_t *size)
{
  (void) dn;
  (void) buffer;
  *size = 0;
  return SANE_STATUS_INVAL;
}

SANE_Status
sanei_bjnp_write_bulk (SANE_Int dn, const SANE_Byte *buffer, size_t *size)
{
  (void) dn;
  (void) buffer;
  *size = 0;
  return SANE_STATUS_INVAL;
}

SANE_Status
sanei_bjnp_read_int (SANE_Int dn, SANE_Byte *buffer, size_t *size)
{
  (void) dn;
  (void) buffer;
  *size = 0;
  return SANE_STATUS_INVAL;
}
