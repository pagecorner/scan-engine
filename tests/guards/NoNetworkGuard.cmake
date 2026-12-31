# scan-engine: the C code linked into the Engine has no way to the network.
# Copyright (C) 2026 Petar Popov
# GPL-2.0-or-later with the SANE exception; see README.md and COPYING.
#
# Fails when an object of the Engine or of a library it links refers to a
# function that makes a socket, sends on one or looks up a host. libusb's
# socket is the exception: it is a netlink one, on which the kernel tells of
# USB devices, and the Android build does not link it. This reads the symbols
# of the host build, so it does not see code compiled only for Android or only
# in a debug build, a system call made by number, or what a library loaded at
# run time does. Run with cmake -P; inputs: NM, FILES (the host build's
# libraries and objects).

execute_process(COMMAND ${NM} -A -u ${FILES} RESULT_VARIABLE result OUTPUT_VARIABLE symbols)
if(NOT result EQUAL 0)
  message(FATAL_ERROR "${NM} failed: ${result}")
endif()

string(REGEX MATCHALL
       "[^\n]*[ \t]U (socket|connect|send|sendto|sendmsg|sendmmsg|getaddrinfo|getnameinfo|gethostby[a-z0-9_]+)(\n|$)"
       found "${symbols}")
set(exception ${found})
list(FILTER exception INCLUDE REGEX "linux_netlink\\.c\\.o:[ \t]+U socket\n")
list(LENGTH exception count)
if(NOT count EQUAL 1)
  message(FATAL_ERROR "libusb's netlink socket is not in ${NM}'s list, so it proves nothing:\n${found}")
endif()

list(REMOVE_ITEM found ${exception})
if(found)
  string(REPLACE ";" "" found "${found}")
  message(FATAL_ERROR "the Engine can reach the network:\n${found}")
endif()
