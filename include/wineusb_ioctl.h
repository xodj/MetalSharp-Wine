/*
 * wineusb.sys user-mode interface.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#ifndef __WINE_WINEUSB_IOCTL_H
#define __WINE_WINEUSB_IOCTL_H

#include "winioctl.h"

#define WINEUSB_IOCTL(n) CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800 + (n), METHOD_BUFFERED, FILE_ANY_ACCESS)

#define IOCTL_WINEUSB_GET_DESCRIPTOR        WINEUSB_IOCTL(0)
#define IOCTL_WINEUSB_CONTROL_TRANSFER      WINEUSB_IOCTL(1)
#define IOCTL_WINEUSB_READ_PIPE             WINEUSB_IOCTL(2)
#define IOCTL_WINEUSB_WRITE_PIPE            WINEUSB_IOCTL(3)
#define IOCTL_WINEUSB_RESET_PIPE            WINEUSB_IOCTL(4)
#define IOCTL_WINEUSB_ABORT_PIPE            WINEUSB_IOCTL(5)
#define IOCTL_WINEUSB_FLUSH_PIPE            WINEUSB_IOCTL(6)
#define IOCTL_WINEUSB_GET_ALT_SETTING       WINEUSB_IOCTL(7)
#define IOCTL_WINEUSB_SET_ALT_SETTING       WINEUSB_IOCTL(8)
#define IOCTL_WINEUSB_GET_PIPE_POLICY       WINEUSB_IOCTL(9)
#define IOCTL_WINEUSB_SET_PIPE_POLICY       WINEUSB_IOCTL(10)
#define IOCTL_WINEUSB_GET_POWER_POLICY      WINEUSB_IOCTL(11)
#define IOCTL_WINEUSB_SET_POWER_POLICY      WINEUSB_IOCTL(12)
#define IOCTL_WINEUSB_QUERY_PIPE            WINEUSB_IOCTL(13)
#define IOCTL_WINEUSB_QUERY_INTERFACE_SETTINGS WINEUSB_IOCTL(14)
#define IOCTL_WINEUSB_QUERY_DEVICE_INFO     WINEUSB_IOCTL(15)

/* Input for IOCTL_WINEUSB_GET_DESCRIPTOR. Output: the descriptor bytes. */
struct wineusb_get_descriptor_request
{
    UCHAR type;
    UCHAR index;
    USHORT language_id;
    ULONG length;
};

/* Input for IOCTL_WINEUSB_CONTROL_TRANSFER. The data stage follows the
 * header for OUT requests, and is returned for IN requests. */
struct wineusb_control_request
{
    UCHAR setup[8];
    UCHAR interface_index;
    ULONG length;
};

/* Input for READ/WRITE/RESET/ABORT/FLUSH pipe. For WRITE the data follows the header. */
struct wineusb_pipe_request
{
    UCHAR interface_index;
    UCHAR pipe_id;
    ULONG length;
};

struct wineusb_alt_setting_request
{
    UCHAR interface_index;
    UCHAR alt_setting;
};

/* Input for GET/SET pipe and power policy. For SET the value follows the header. */
struct wineusb_policy_request
{
    UCHAR interface_index;
    UCHAR pipe_id;
    ULONG policy_type;
    ULONG length;
};

struct wineusb_query_pipe_request
{
    UCHAR interface_index;
    UCHAR alt_setting;
    UCHAR index;
};

/* Output for IOCTL_WINEUSB_QUERY_PIPE. */
struct wineusb_pipe_info
{
    ULONG type;
    UCHAR pipe_id;
    USHORT max_packet_size;
    UCHAR interval;
};

struct wineusb_device_info_request
{
    ULONG info_type;
    ULONG length;
};

#endif /* __WINE_WINEUSB_IOCTL_H */
