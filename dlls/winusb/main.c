/*
 * WinUSB user-mode library
 *
 * Copyright (C) 2022 Mohamad Al-Jaf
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

#include <stdarg.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#include "windef.h"
#include "winbase.h"
#include "winioctl.h"
#include "winusb.h"

#include "wine/debug.h"

#include "winusb_ioctl.h"

WINE_DEFAULT_DEBUG_CHANNEL(winusb);
WINE_DECLARE_DEBUG_CHANNEL(usbcap);

#define MAX_PIPES 32

struct pipe_info
{
    UCHAR address;
    UCHAR type;
    USHORT max_packet;
    UCHAR interval;
    ULONG timeout;
};

struct winusb
{
    HANDLE device;
    UCHAR *config;
    ULONG config_length;
    UCHAR interface_number;
    UCHAR alt_setting;
    struct pipe_info pipes[MAX_PIPES];
    unsigned int pipe_count;
};

/* Buffered ioctls cannot report a transfer size larger than their output
 * buffer, which is empty for OUT transfers. Remember the length of
 * asynchronous OUT transfers so WinUsb_GetOverlappedResult() can report it. */
#define MAX_PENDING_WRITES 128

static CRITICAL_SECTION write_cs;
static CRITICAL_SECTION_DEBUG write_cs_debug =
{
    0, 0, &write_cs,
    { &write_cs_debug.ProcessLocksList, &write_cs_debug.ProcessLocksList },
    0, 0, { (DWORD_PTR)(__FILE__ ": write_cs") }
};
static CRITICAL_SECTION write_cs = { &write_cs_debug, -1, 0, 0, 0, 0 };

static struct
{
    OVERLAPPED *overlapped;
    DWORD length;
} pending_writes[MAX_PENDING_WRITES];
static unsigned int pending_write_next;

static void remember_write(OVERLAPPED *overlapped, DWORD length)
{
    unsigned int i;

    EnterCriticalSection(&write_cs);
    for (i = 0; i < MAX_PENDING_WRITES; ++i)
        if (pending_writes[i].overlapped == overlapped) break;
    if (i == MAX_PENDING_WRITES)
    {
        i = pending_write_next++ % MAX_PENDING_WRITES;
    }
    pending_writes[i].overlapped = overlapped;
    pending_writes[i].length = length;
    LeaveCriticalSection(&write_cs);
}

static BOOL take_write(OVERLAPPED *overlapped, DWORD *length)
{
    BOOL found = FALSE;
    unsigned int i;

    EnterCriticalSection(&write_cs);
    for (i = 0; i < MAX_PENDING_WRITES; ++i)
    {
        if (pending_writes[i].overlapped == overlapped)
        {
            *length = pending_writes[i].length;
            pending_writes[i].overlapped = NULL;
            found = TRUE;
            break;
        }
    }
    LeaveCriticalSection(&write_cs);
    return found;
}

/* Traffic capture: WINEDEBUG=+usbcap prints every transfer with a hex dump. */
static void capture(const char *dir, UCHAR ep, const UCHAR *data, ULONG length, const char *extra)
{
    static const char hex[] = "0123456789abcdef";
    char text[3 * 240 + 8], *out = text;
    ULONG i, n = min(length, 240);

    if (!TRACE_ON(usbcap)) return;
    for (i = 0; i < n; ++i)
    {
        *out++ = hex[data[i] >> 4];
        *out++ = hex[data[i] & 15];
        *out++ = ' ';
    }
    if (length > n) { *out++ = '.'; *out++ = '.'; *out++ = '.'; }
    *out = 0;
    TRACE_(usbcap)("%s ep=%02x len=%lu%s: %s\n", dir, ep, length, extra, text);
}

#define MAX_PENDING_READS 128
static struct
{
    OVERLAPPED *overlapped;
    UCHAR *buffer;
    UCHAR ep;
} pending_reads[MAX_PENDING_READS];
static unsigned int pending_read_next;

static void remember_read(OVERLAPPED *overlapped, UCHAR *buffer, UCHAR ep)
{
    unsigned int i;

    EnterCriticalSection(&write_cs);
    for (i = 0; i < MAX_PENDING_READS; ++i)
        if (pending_reads[i].overlapped == overlapped) break;
    if (i == MAX_PENDING_READS) i = pending_read_next++ % MAX_PENDING_READS;
    pending_reads[i].overlapped = overlapped;
    pending_reads[i].buffer = buffer;
    pending_reads[i].ep = ep;
    LeaveCriticalSection(&write_cs);
}

static void complete_read(OVERLAPPED *overlapped, DWORD length)
{
    unsigned int i;

    EnterCriticalSection(&write_cs);
    for (i = 0; i < MAX_PENDING_READS; ++i)
    {
        if (pending_reads[i].overlapped == overlapped)
        {
            capture("IN ", pending_reads[i].ep, pending_reads[i].buffer, length, "");
            pending_reads[i].overlapped = NULL;
            break;
        }
    }
    LeaveCriticalSection(&write_cs);
}

static BOOL device_ioctl(struct winusb *winusb, DWORD code, void *in, DWORD in_size,
        void *out, DWORD out_size, DWORD *ret_size, OVERLAPPED *overlapped)
{
    OVERLAPPED sync = {0};
    DWORD size = 0;
    BOOL ret;

    if (overlapped)
        return DeviceIoControl(winusb->device, code, in, in_size, out, out_size, ret_size, overlapped);

    if (!(sync.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL))) return FALSE;
    ret = DeviceIoControl(winusb->device, code, in, in_size, out, out_size, &size, &sync);
    if (!ret && GetLastError() == ERROR_IO_PENDING)
        ret = GetOverlappedResult(winusb->device, &sync, &size, TRUE);
    CloseHandle(sync.hEvent);
    if (ret_size) *ret_size = size;
    return ret;
}

static struct pipe_info *find_pipe(struct winusb *winusb, UCHAR address)
{
    unsigned int i;

    for (i = 0; i < winusb->pipe_count; ++i)
        if (winusb->pipes[i].address == address) return &winusb->pipes[i];
    SetLastError(ERROR_INVALID_PARAMETER);
    return NULL;
}

/* Collect the endpoints of the current alternate setting of our interface. */
static void parse_pipes(struct winusb *winusb)
{
    const UCHAR *p = winusb->config, *end = winusb->config + winusb->config_length;
    BOOL in_alt = FALSE;

    winusb->pipe_count = 0;
    while (p + 2 <= end && p[0] >= 2 && p + p[0] <= end)
    {
        if (p[1] == USB_INTERFACE_DESCRIPTOR_TYPE && p[0] >= sizeof(USB_INTERFACE_DESCRIPTOR))
        {
            const USB_INTERFACE_DESCRIPTOR *iface = (const USB_INTERFACE_DESCRIPTOR *)p;
            in_alt = iface->bInterfaceNumber == winusb->interface_number
                    && iface->bAlternateSetting == winusb->alt_setting;
        }
        else if (p[1] == USB_ENDPOINT_DESCRIPTOR_TYPE && in_alt && p[0] >= sizeof(USB_ENDPOINT_DESCRIPTOR)
                && winusb->pipe_count < MAX_PIPES)
        {
            const USB_ENDPOINT_DESCRIPTOR *ep = (const USB_ENDPOINT_DESCRIPTOR *)p;
            struct pipe_info *pipe = &winusb->pipes[winusb->pipe_count++];

            pipe->address = ep->bEndpointAddress;
            pipe->type = ep->bmAttributes & 3;
            pipe->max_packet = ep->wMaxPacketSize;
            pipe->interval = ep->bInterval;
            pipe->timeout = 0;
        }
        p += p[0];
    }
}

/***********************************************************************
 *           WinUsb_Initialize (winusb.@)
 */
BOOL WINAPI WinUsb_Initialize(HANDLE device, WINUSB_INTERFACE_HANDLE *handle)
{
    struct winusb_get_descriptor_params params = {USB_CONFIGURATION_DESCRIPTOR_TYPE, 0, 0, 0};
    struct winusb_claim_params claim = {0};
    USB_CONFIGURATION_DESCRIPTOR header;
    struct winusb *winusb;
    const UCHAR *p, *end;
    DWORD size;

    TRACE("device %p, handle %p.\n", device, handle);

    if (!handle || device == INVALID_HANDLE_VALUE)
    {
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }

    if (!(winusb = calloc(1, sizeof(*winusb))))
    {
        SetLastError(ERROR_OUTOFMEMORY);
        return FALSE;
    }
    winusb->device = device;

    /* Read the configuration descriptor, first its header, then everything. */
    params.length = sizeof(header);
    if (!device_ioctl(winusb, IOCTL_WINEUSB_GET_DESCRIPTOR, &params, sizeof(params),
            &header, sizeof(header), &size, NULL) || size < sizeof(header))
    {
        WARN("Failed to read the configuration descriptor, error %lu.\n", GetLastError());
        goto fail;
    }

    params.length = header.wTotalLength;
    if (!(winusb->config = malloc(params.length)))
    {
        SetLastError(ERROR_OUTOFMEMORY);
        goto fail;
    }
    if (!device_ioctl(winusb, IOCTL_WINEUSB_GET_DESCRIPTOR, &params, sizeof(params),
            winusb->config, params.length, &size, NULL))
    {
        WARN("Failed to read the configuration descriptor, error %lu.\n", GetLastError());
        goto fail;
    }
    winusb->config_length = size;

    /* WinUSB binds to the first interface of the configuration. */
    p = winusb->config;
    end = p + winusb->config_length;
    winusb->interface_number = 0;
    while (p + 2 <= end && p[0] >= 2 && p + p[0] <= end)
    {
        if (p[1] == USB_INTERFACE_DESCRIPTOR_TYPE && p[0] >= sizeof(USB_INTERFACE_DESCRIPTOR))
        {
            winusb->interface_number = ((const USB_INTERFACE_DESCRIPTOR *)p)->bInterfaceNumber;
            break;
        }
        p += p[0];
    }
    winusb->alt_setting = 0;
    parse_pipes(winusb);

    claim.interface = winusb->interface_number;
    if (!device_ioctl(winusb, IOCTL_WINEUSB_CLAIM, &claim, sizeof(claim), NULL, 0, NULL, NULL))
        WARN("Failed to claim interface %u, error %lu.\n", claim.interface, GetLastError());

    TRACE("Initialized interface %u with %u pipes.\n", winusb->interface_number, winusb->pipe_count);
    *handle = winusb;
    return TRUE;

fail:
    free(winusb->config);
    free(winusb);
    return FALSE;
}

/***********************************************************************
 *           WinUsb_Free (winusb.@)
 */
BOOL WINAPI WinUsb_Free(WINUSB_INTERFACE_HANDLE handle)
{
    struct winusb *winusb = handle;

    TRACE("handle %p.\n", handle);

    if (!winusb)
    {
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    free(winusb->config);
    free(winusb);
    return TRUE;
}

/***********************************************************************
 *           WinUsb_GetAssociatedInterface (winusb.@)
 */
BOOL WINAPI WinUsb_GetAssociatedInterface(WINUSB_INTERFACE_HANDLE handle, UCHAR index,
        WINUSB_INTERFACE_HANDLE *associated)
{
    FIXME("handle %p, index %u, associated %p: not supported.\n", handle, index, associated);
    SetLastError(ERROR_NOT_SUPPORTED);
    return FALSE;
}

/***********************************************************************
 *           WinUsb_QueryInterfaceSettings (winusb.@)
 */
BOOL WINAPI WinUsb_QueryInterfaceSettings(WINUSB_INTERFACE_HANDLE handle, UCHAR alt_setting,
        USB_INTERFACE_DESCRIPTOR *desc)
{
    struct winusb *winusb = handle;
    const UCHAR *p, *end;

    TRACE("handle %p, alt_setting %u, desc %p.\n", handle, alt_setting, desc);

    if (!winusb || !desc)
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    p = winusb->config;
    end = p + winusb->config_length;
    while (p + 2 <= end && p[0] >= 2 && p + p[0] <= end)
    {
        if (p[1] == USB_INTERFACE_DESCRIPTOR_TYPE && p[0] >= sizeof(USB_INTERFACE_DESCRIPTOR))
        {
            const USB_INTERFACE_DESCRIPTOR *iface = (const USB_INTERFACE_DESCRIPTOR *)p;
            if (iface->bInterfaceNumber == winusb->interface_number && iface->bAlternateSetting == alt_setting)
            {
                *desc = *iface;
                return TRUE;
            }
        }
        p += p[0];
    }

    SetLastError(ERROR_NO_MORE_ITEMS);
    return FALSE;
}

/***********************************************************************
 *           WinUsb_QueryDeviceInformation (winusb.@)
 */
BOOL WINAPI WinUsb_QueryDeviceInformation(WINUSB_INTERFACE_HANDLE handle, ULONG type, ULONG *length, void *buffer)
{
    TRACE("handle %p, type %#lx, length %p, buffer %p.\n", handle, type, length, buffer);

    if (!handle || !length || (*length && !buffer) || type != DEVICE_SPEED)
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    if (*length < sizeof(UCHAR))
    {
        *length = sizeof(UCHAR);
        SetLastError(ERROR_INSUFFICIENT_BUFFER);
        return FALSE;
    }
    *(UCHAR *)buffer = FullSpeed;
    *length = sizeof(UCHAR);
    return TRUE;
}

/***********************************************************************
 *           WinUsb_QueryPipe (winusb.@)
 */
BOOL WINAPI WinUsb_QueryPipe(WINUSB_INTERFACE_HANDLE handle, UCHAR alt_setting, UCHAR index,
        WINUSB_PIPE_INFORMATION *info)
{
    struct winusb *winusb = handle;
    const struct pipe_info *pipe;

    TRACE("handle %p, alt_setting %u, index %u, info %p.\n", handle, alt_setting, index, info);

    if (!winusb || !info)
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    if (alt_setting != winusb->alt_setting)
    {
        FIXME("Querying pipes of non-current alternate setting %u is not supported.\n", alt_setting);
        SetLastError(ERROR_NOT_SUPPORTED);
        return FALSE;
    }
    if (index >= winusb->pipe_count)
    {
        SetLastError(ERROR_NO_MORE_ITEMS);
        return FALSE;
    }

    pipe = &winusb->pipes[index];
    info->PipeType = pipe->type;
    info->PipeId = pipe->address;
    info->MaximumPacketSize = pipe->max_packet;
    info->Interval = pipe->interval;
    return TRUE;
}

/***********************************************************************
 *           WinUsb_GetCurrentAlternateSetting (winusb.@)
 */
BOOL WINAPI WinUsb_GetCurrentAlternateSetting(WINUSB_INTERFACE_HANDLE handle, UCHAR *alt_setting)
{
    struct winusb *winusb = handle;

    TRACE("handle %p, alt_setting %p.\n", handle, alt_setting);

    if (!winusb || !alt_setting)
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    *alt_setting = winusb->alt_setting;
    return TRUE;
}

/***********************************************************************
 *           WinUsb_SetCurrentAlternateSetting (winusb.@)
 */
BOOL WINAPI WinUsb_SetCurrentAlternateSetting(WINUSB_INTERFACE_HANDLE handle, UCHAR alt_setting)
{
    struct winusb *winusb = handle;
    struct winusb_claim_params params = {0};

    TRACE("handle %p, alt_setting %u.\n", handle, alt_setting);

    if (!winusb)
    {
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    params.interface = winusb->interface_number;
    params.alt_setting = alt_setting;
    if (!device_ioctl(winusb, IOCTL_WINEUSB_CLAIM, &params, sizeof(params), NULL, 0, NULL, NULL))
        return FALSE;
    winusb->alt_setting = alt_setting;
    parse_pipes(winusb);
    return TRUE;
}

/***********************************************************************
 *           WinUsb_GetDescriptor (winusb.@)
 */
BOOL WINAPI WinUsb_GetDescriptor(WINUSB_INTERFACE_HANDLE handle, UCHAR type, UCHAR index, USHORT language,
        UCHAR *buffer, ULONG length, ULONG *transferred)
{
    struct winusb *winusb = handle;
    struct winusb_get_descriptor_params params = {type, index, language, length};
    DWORD size = 0;
    BOOL ret;

    TRACE("handle %p, type %#x, index %u, language %#x, buffer %p, length %lu, transferred %p.\n",
            handle, type, index, language, buffer, length, transferred);

    if (!winusb)
    {
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    ret = device_ioctl(winusb, IOCTL_WINEUSB_GET_DESCRIPTOR, &params, sizeof(params),
            buffer, length, &size, NULL);
    if (ret && transferred) *transferred = size;
    return ret;
}

/***********************************************************************
 *           WinUsb_ControlTransfer (winusb.@)
 */
BOOL WINAPI WinUsb_ControlTransfer(WINUSB_INTERFACE_HANDLE handle, WINUSB_SETUP_PACKET setup, UCHAR *buffer,
        ULONG length, ULONG *transferred, OVERLAPPED *overlapped)
{
    struct winusb *winusb = handle;
    struct winusb_control_params *params;
    BOOL ret, is_in = !!(setup.RequestType & 0x80);
    DWORD in_size = sizeof(*params), size = 0;
    UCHAR *in;

    TRACE("handle %p, request_type %#x, request %#x, value %#x, index %#x, length %#x, buffer %p, "
            "buffer_length %lu, transferred %p, overlapped %p.\n", handle, setup.RequestType, setup.Request,
            setup.Value, setup.Index, setup.Length, buffer, length, transferred, overlapped);

    if (!winusb)
    {
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    if (length > setup.Length) length = setup.Length;

    if (!is_in) in_size += length;
    if (!(in = calloc(1, in_size)))
    {
        SetLastError(ERROR_OUTOFMEMORY);
        return FALSE;
    }
    params = (void *)in;
    params->request_type = setup.RequestType;
    params->request = setup.Request;
    params->value = setup.Value;
    params->index = setup.Index;
    params->length = length;
    params->timeout = 0;
    if (!is_in && length) memcpy(in + sizeof(*params), buffer, length);

    ret = device_ioctl(winusb, IOCTL_WINEUSB_CONTROL, in, in_size, is_in ? buffer : NULL,
            is_in ? length : 0, &size, overlapped);
    if (overlapped && !is_in && (ret || GetLastError() == ERROR_IO_PENDING)) remember_write(overlapped, length);
    {
        char extra[64];
        snprintf(extra, sizeof(extra), " setup=%02x/%02x/%04x/%04x/%04x", setup.RequestType, setup.Request,
                setup.Value, setup.Index, setup.Length);
        if (!is_in) capture("CTL-OUT", 0, buffer, length, extra);
        else if (overlapped) remember_read(overlapped, buffer, 0);
        else capture("CTL-IN ", 0, buffer, size, extra);
    }
    if (ret && transferred) *transferred = is_in ? size : length;
    free(in);
    return ret;
}

static BOOL pipe_transfer(struct winusb *winusb, UCHAR address, UCHAR *buffer, ULONG length,
        ULONG *transferred, OVERLAPPED *overlapped, BOOL read)
{
    struct winusb_transfer_params *params;
    struct pipe_info *pipe;
    DWORD in_size = sizeof(*params), size = 0;
    UCHAR *in;
    BOOL ret;

    if (!winusb)
    {
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    if (!(pipe = find_pipe(winusb, address))) return FALSE;
    if (!!(address & 0x80) != read)
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    if (pipe->type != UsbdPipeTypeBulk && pipe->type != UsbdPipeTypeInterrupt)
    {
        FIXME("Unsupported pipe type %u.\n", pipe->type);
        SetLastError(ERROR_NOT_SUPPORTED);
        return FALSE;
    }

    if (!read) in_size += length;
    if (!(in = calloc(1, in_size)))
    {
        SetLastError(ERROR_OUTOFMEMORY);
        return FALSE;
    }
    params = (void *)in;
    params->pipe.endpoint = address;
    params->pipe.type = pipe->type;
    params->length = length;
    params->timeout = pipe->timeout;
    if (!read && length) memcpy(in + sizeof(*params), buffer, length);

    ret = device_ioctl(winusb, IOCTL_WINEUSB_TRANSFER, in, in_size, read ? buffer : NULL,
            read ? length : 0, &size, overlapped);
    if (overlapped && !read && (ret || GetLastError() == ERROR_IO_PENDING)) remember_write(overlapped, length);
    if (!read) capture("OUT", address, buffer, length, ret || GetLastError() == ERROR_IO_PENDING ? "" : " FAILED");
    else if (overlapped) remember_read(overlapped, buffer, address);
    else if (ret) capture("IN ", address, buffer, size, "");
    else capture("IN ", address, buffer, 0, " FAILED");
    if (ret && transferred) *transferred = read ? size : length;
    free(in);
    return ret;
}

/***********************************************************************
 *           WinUsb_ReadPipe (winusb.@)
 */
BOOL WINAPI WinUsb_ReadPipe(WINUSB_INTERFACE_HANDLE handle, UCHAR address, UCHAR *buffer, ULONG length,
        ULONG *transferred, OVERLAPPED *overlapped)
{
    TRACE("handle %p, address %#x, buffer %p, length %lu, transferred %p, overlapped %p.\n",
            handle, address, buffer, length, transferred, overlapped);

    return pipe_transfer(handle, address, buffer, length, transferred, overlapped, TRUE);
}

/***********************************************************************
 *           WinUsb_WritePipe (winusb.@)
 */
BOOL WINAPI WinUsb_WritePipe(WINUSB_INTERFACE_HANDLE handle, UCHAR address, UCHAR *buffer, ULONG length,
        ULONG *transferred, OVERLAPPED *overlapped)
{
    TRACE("handle %p, address %#x, buffer %p, length %lu, transferred %p, overlapped %p.\n",
            handle, address, buffer, length, transferred, overlapped);

    return pipe_transfer(handle, address, buffer, length, transferred, overlapped, FALSE);
}

/***********************************************************************
 *           WinUsb_GetOverlappedResult (winusb.@)
 */
BOOL WINAPI WinUsb_GetOverlappedResult(WINUSB_INTERFACE_HANDLE handle, OVERLAPPED *overlapped,
        DWORD *transferred, BOOL wait)
{
    struct winusb *winusb = handle;

    TRACE("handle %p, overlapped %p, transferred %p, wait %d.\n", handle, overlapped, transferred, wait);

    if (!winusb)
    {
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    {
        BOOL ret = GetOverlappedResult(winusb->device, overlapped, transferred, wait);
        DWORD length;

        if (ret && take_write(overlapped, &length) && transferred) *transferred = length;
        if (ret) complete_read(overlapped, overlapped->InternalHigh);
        return ret;
    }
}

static BOOL pipe_request(WINUSB_INTERFACE_HANDLE handle, UCHAR address, DWORD code)
{
    struct winusb *winusb = handle;
    struct winusb_pipe_params params = {0};
    struct pipe_info *pipe;

    if (!winusb)
    {
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    if (!(pipe = find_pipe(winusb, address))) return FALSE;
    params.endpoint = address;
    params.type = pipe->type;
    return device_ioctl(winusb, code, &params, sizeof(params), NULL, 0, NULL, NULL);
}

/***********************************************************************
 *           WinUsb_ResetPipe (winusb.@)
 */
BOOL WINAPI WinUsb_ResetPipe(WINUSB_INTERFACE_HANDLE handle, UCHAR address)
{
    TRACE("handle %p, address %#x.\n", handle, address);

    return pipe_request(handle, address, IOCTL_WINEUSB_RESET_PIPE);
}

/***********************************************************************
 *           WinUsb_AbortPipe (winusb.@)
 */
BOOL WINAPI WinUsb_AbortPipe(WINUSB_INTERFACE_HANDLE handle, UCHAR address)
{
    TRACE("handle %p, address %#x.\n", handle, address);

    return pipe_request(handle, address, IOCTL_WINEUSB_ABORT_PIPE);
}

/***********************************************************************
 *           WinUsb_FlushPipe (winusb.@)
 */
BOOL WINAPI WinUsb_FlushPipe(WINUSB_INTERFACE_HANDLE handle, UCHAR address)
{
    struct winusb *winusb = handle;

    TRACE("handle %p, address %#x.\n", handle, address);

    if (!winusb)
    {
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    /* There is no host-side buffering to drop. */
    return find_pipe(winusb, address) != NULL;
}

/***********************************************************************
 *           WinUsb_SetPipePolicy (winusb.@)
 */
BOOL WINAPI WinUsb_SetPipePolicy(WINUSB_INTERFACE_HANDLE handle, UCHAR address, ULONG type,
        ULONG length, void *value)
{
    struct winusb *winusb = handle;
    struct pipe_info *pipe;

    TRACE("handle %p, address %#x, type %#lx, length %lu, value %p.\n", handle, address, type, length, value);

    if (!winusb)
    {
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    if (!(pipe = find_pipe(winusb, address))) return FALSE;

    switch (type)
    {
        case PIPE_TRANSFER_TIMEOUT:
            if (length != sizeof(ULONG) || !value)
            {
                SetLastError(ERROR_INVALID_PARAMETER);
                return FALSE;
            }
            pipe->timeout = *(ULONG *)value;
            return TRUE;

        case SHORT_PACKET_TERMINATE:
        case AUTO_CLEAR_STALL:
        case IGNORE_SHORT_PACKETS:
        case ALLOW_PARTIAL_READS:
        case AUTO_FLUSH:
        case RAW_IO:
        case RESET_PIPE_ON_RESUME:
            FIXME("Pipe policy %#lx is accepted but not implemented.\n", type);
            return TRUE;

        default:
            SetLastError(ERROR_INVALID_PARAMETER);
            return FALSE;
    }
}

/***********************************************************************
 *           WinUsb_GetPipePolicy (winusb.@)
 */
BOOL WINAPI WinUsb_GetPipePolicy(WINUSB_INTERFACE_HANDLE handle, UCHAR address, ULONG type,
        ULONG *length, void *value)
{
    struct winusb *winusb = handle;
    struct pipe_info *pipe;

    TRACE("handle %p, address %#x, type %#lx, length %p, value %p.\n", handle, address, type, length, value);

    if (!winusb || !length || !value)
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    if (!(pipe = find_pipe(winusb, address))) return FALSE;

    switch (type)
    {
        case PIPE_TRANSFER_TIMEOUT:
        case MAXIMUM_TRANSFER_SIZE:
            if (*length < sizeof(ULONG))
            {
                *length = sizeof(ULONG);
                SetLastError(ERROR_INSUFFICIENT_BUFFER);
                return FALSE;
            }
            *(ULONG *)value = (type == PIPE_TRANSFER_TIMEOUT) ? pipe->timeout : 0x10000;
            *length = sizeof(ULONG);
            return TRUE;

        case SHORT_PACKET_TERMINATE:
        case AUTO_CLEAR_STALL:
        case IGNORE_SHORT_PACKETS:
        case ALLOW_PARTIAL_READS:
        case AUTO_FLUSH:
        case RAW_IO:
        case RESET_PIPE_ON_RESUME:
            if (*length < sizeof(UCHAR))
            {
                *length = sizeof(UCHAR);
                SetLastError(ERROR_INSUFFICIENT_BUFFER);
                return FALSE;
            }
            *(UCHAR *)value = 0;
            *length = sizeof(UCHAR);
            return TRUE;

        default:
            SetLastError(ERROR_INVALID_PARAMETER);
            return FALSE;
    }
}

/***********************************************************************
 *           WinUsb_SetPowerPolicy (winusb.@)
 */
BOOL WINAPI WinUsb_SetPowerPolicy(WINUSB_INTERFACE_HANDLE handle, ULONG type, ULONG length, void *value)
{
    FIXME("handle %p, type %#lx, length %lu, value %p: ignored.\n", handle, type, length, value);

    if (!handle)
    {
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    return TRUE;
}

/***********************************************************************
 *           WinUsb_GetPowerPolicy (winusb.@)
 */
BOOL WINAPI WinUsb_GetPowerPolicy(WINUSB_INTERFACE_HANDLE handle, ULONG type, ULONG *length, void *value)
{
    FIXME("handle %p, type %#lx, length %p, value %p: returning zero.\n", handle, type, length, value);

    if (!handle || !length || !value)
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    if (*length) memset(value, 0, *length);
    return TRUE;
}

/***********************************************************************
 *           WinUsb_ParseDescriptors (winusb.@)
 */
USB_COMMON_DESCRIPTOR * WINAPI WinUsb_ParseDescriptors(void *buffer, ULONG length, void *start, LONG type)
{
    UCHAR *p = start, *begin = buffer, *end = begin + length;

    TRACE("buffer %p, length %lu, start %p, type %ld.\n", buffer, length, start, type);

    if (!buffer || !start || p < begin || p >= end)
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return NULL;
    }
    while (p + 2 <= end && p[0] >= 2 && p + p[0] <= end)
    {
        if (type == -1 || p[1] == type) return (USB_COMMON_DESCRIPTOR *)p;
        p += p[0];
    }
    SetLastError(ERROR_NOT_FOUND);
    return NULL;
}

/***********************************************************************
 *           WinUsb_ParseConfigurationDescriptor (winusb.@)
 */
USB_INTERFACE_DESCRIPTOR * WINAPI WinUsb_ParseConfigurationDescriptor(USB_CONFIGURATION_DESCRIPTOR *config,
        void *start, LONG interface_number, LONG alt_setting, LONG class, LONG subclass, LONG protocol)
{
    UCHAR *p = start, *begin = (UCHAR *)config, *end;

    TRACE("config %p, start %p, interface %ld, alt %ld, class %ld, subclass %ld, protocol %ld.\n",
            config, start, interface_number, alt_setting, class, subclass, protocol);

    if (!config || !start)
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return NULL;
    }
    end = begin + config->wTotalLength;
    if (p < begin || p >= end)
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return NULL;
    }

    while (p + 2 <= end && p[0] >= 2 && p + p[0] <= end)
    {
        if (p[1] == USB_INTERFACE_DESCRIPTOR_TYPE && p[0] >= sizeof(USB_INTERFACE_DESCRIPTOR))
        {
            USB_INTERFACE_DESCRIPTOR *iface = (USB_INTERFACE_DESCRIPTOR *)p;

            if ((interface_number == -1 || iface->bInterfaceNumber == interface_number)
                    && (alt_setting == -1 || iface->bAlternateSetting == alt_setting)
                    && (class == -1 || iface->bInterfaceClass == class)
                    && (subclass == -1 || iface->bInterfaceSubClass == subclass)
                    && (protocol == -1 || iface->bInterfaceProtocol == protocol))
                return iface;
        }
        p += p[0];
    }
    SetLastError(ERROR_NOT_FOUND);
    return NULL;
}
