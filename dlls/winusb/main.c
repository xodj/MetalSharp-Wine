/*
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
#include <string.h>

#include "windef.h"
#include "winbase.h"
#include "winioctl.h"
#include "winusb.h"
#include "wineusb_ioctl.h"

#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(winusb);

struct winusb_interface
{
    HANDLE device;
    UCHAR interface_index;
};

/* The device handle is opened with FILE_FLAG_OVERLAPPED. DeviceIoControl() without an
 * OVERLAPPED returns ERROR_IO_PENDING for any request the driver completes later, so every
 * request goes through an OVERLAPPED. A caller's OVERLAPPED is passed on unchanged and the
 * caller collects the result with WinUsb_GetOverlappedResult(). Otherwise this function
 * waits for the driver to complete the request. */
static BOOL do_ioctl(HANDLE device, DWORD code, const void *in, DWORD in_len, void *out, DWORD out_len,
        OVERLAPPED *caller_ov, DWORD *bytes)
{
    OVERLAPPED local = {0};
    OVERLAPPED *ov = caller_ov;
    DWORD dummy = 0, err;
    BOOL ret;

    if (!bytes)
        bytes = &dummy;
    if (!ov)
    {
        if (!(local.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL)))
            return FALSE;
        ov = &local;
    }

    /* The count is read from the OVERLAPPED, not from lpBytesReturned, because a pending
     * request may complete after the caller's counter is gone. */
    ret = DeviceIoControl(device, code, (void *)in, in_len, out, out_len, NULL, ov);
    if (!ret && GetLastError() == ERROR_IO_PENDING && !caller_ov)
        ret = GetOverlappedResult(device, ov, bytes, TRUE);
    else if (ret)
        ret = GetOverlappedResult(device, ov, bytes, FALSE);

    if (!caller_ov)
    {
        err = GetLastError();
        CloseHandle(local.hEvent);
        SetLastError(err);
    }
    return ret;
}

/* Synchronous request. Output-carrying or header-only requests use this too. */
static BOOL winusb_ioctl(struct winusb_interface *iface, DWORD code, const void *in, DWORD in_len,
        void *out, DWORD out_len, DWORD *ret_len, OVERLAPPED *ov)
{
    return do_ioctl(iface->device, code, in, in_len, out, out_len, ov, ret_len);
}

/* Synchronous request with a header followed by an input payload. */
static BOOL winusb_ioctl_in(struct winusb_interface *iface, DWORD code, const void *header, DWORD header_len,
        const void *payload, DWORD payload_len, DWORD *ret_len)
{
    DWORD total = header_len + payload_len;
    BYTE *buf;
    BOOL ret;

    if (!(buf = HeapAlloc(GetProcessHeap(), 0, total)))
    {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
    memcpy(buf, header, header_len);
    if (payload_len)
        memcpy(buf + header_len, payload, payload_len);
    ret = do_ioctl(iface->device, code, buf, total, NULL, 0, NULL, ret_len);
    HeapFree(GetProcessHeap(), 0, buf);
    return ret;
}

static BOOL check_iface(WINUSB_INTERFACE_HANDLE handle, struct winusb_interface **iface)
{
    *iface = handle;
    if (!*iface)
    {
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    return TRUE;
}

/***********************************************************************
 *           WinUsb_Initialize (winusb.@)
 */
BOOL WINAPI WinUsb_Initialize(HANDLE device, PWINUSB_INTERFACE_HANDLE handle)
{
    struct winusb_interface *iface;

    TRACE("(%p, %p)\n", device, handle);

    if (!handle)
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    if (!(iface = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*iface))))
    {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
    iface->device = device;
    *handle = iface;
    return TRUE;
}

/***********************************************************************
 *           WinUsb_Free (winusb.@)
 */
BOOL WINAPI WinUsb_Free(WINUSB_INTERFACE_HANDLE handle)
{
    TRACE("(%p)\n", handle);

    if (!handle)
    {
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    HeapFree(GetProcessHeap(), 0, handle);
    return TRUE;
}

/***********************************************************************
 *           WinUsb_GetDescriptor (winusb.@)
 */
BOOL WINAPI WinUsb_GetDescriptor(WINUSB_INTERFACE_HANDLE handle, UCHAR type, UCHAR index,
        USHORT language_id, PUCHAR buffer, ULONG length, PULONG transferred)
{
    struct winusb_interface *iface;
    struct wineusb_get_descriptor_request req;
    ULONG buffer_size;
    BYTE *io_buffer;
    DWORD ret_len = 0;
    BOOL ret;

    TRACE("(%p, %#x, %u, %#x, %p, %lu, %p)\n", handle, type, index, language_id,
            buffer, length, transferred);

    if (!check_iface(handle, &iface))
        return FALSE;
    if (!buffer || !length)
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    req.type = type;
    req.index = index;
    req.language_id = language_id;
    req.length = length;

    /* METHOD_BUFFERED: input and output share one buffer. */
    buffer_size = sizeof(req) > length ? sizeof(req) : length;
    if (!(io_buffer = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, buffer_size)))
    {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
    memcpy(io_buffer, &req, sizeof(req));

    ret = do_ioctl(iface->device, IOCTL_WINEUSB_GET_DESCRIPTOR, io_buffer, buffer_size,
            io_buffer, buffer_size, NULL, &ret_len);
    if (ret)
    {
        if (ret_len > length)
            ret_len = length;
        memcpy(buffer, io_buffer, ret_len);
        if (transferred)
            *transferred = ret_len;
    }

    HeapFree(GetProcessHeap(), 0, io_buffer);
    return ret;
}

/***********************************************************************
 *           WinUsb_ControlTransfer (winusb.@)
 */
BOOL WINAPI WinUsb_ControlTransfer(WINUSB_INTERFACE_HANDLE handle, WINUSB_SETUP_PACKET setup,
        PUCHAR buffer, ULONG length, PULONG transferred, LPOVERLAPPED overlapped)
{
    struct winusb_interface *iface;
    struct wineusb_control_request req;
    DWORD ret_len = 0;
    BOOL ret;

    TRACE("(%p, %u, %u, %u, %lu)\n", handle, setup.RequestType, setup.Request, setup.Value, length);

    if (!check_iface(handle, &iface))
        return FALSE;
    if (length && !buffer)
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    memset(&req, 0, sizeof(req));
    memcpy(req.setup, &setup, sizeof(req.setup));
    req.interface_index = iface->interface_index;
    req.length = length;

    if (setup.RequestType & 0x80)
    {
        /* Device-to-host: the data stage is the output buffer. */
        ret = winusb_ioctl(iface, IOCTL_WINEUSB_CONTROL_TRANSFER, &req, sizeof(req),
                buffer, length, &ret_len, overlapped);
    }
    else
    {
        /* Host-to-device: the data stage is copied into the input buffer.
         * That copy cannot outlive this call, so overlapped OUT is refused. */
        if (overlapped)
        {
            FIXME("Overlapped host-to-device control transfers are not supported.\n");
            SetLastError(ERROR_NOT_SUPPORTED);
            return FALSE;
        }
        ret = winusb_ioctl_in(iface, IOCTL_WINEUSB_CONTROL_TRANSFER, &req, sizeof(req),
                buffer, length, &ret_len);
    }

    if (transferred && (!overlapped || ret))
        *transferred = ret_len;
    return ret;
}

/***********************************************************************
 *           WinUsb_ReadPipe (winusb.@)
 */
BOOL WINAPI WinUsb_ReadPipe(WINUSB_INTERFACE_HANDLE handle, UCHAR pipe, PUCHAR buffer, ULONG length,
        PULONG transferred, LPOVERLAPPED overlapped)
{
    struct winusb_interface *iface;
    struct wineusb_pipe_request req;
    DWORD ret_len = 0;
    BOOL ret;

    TRACE("(%p, %#x, %p, %lu, %p, %p)\n", handle, pipe, buffer, length, transferred, overlapped);

    if (!check_iface(handle, &iface))
        return FALSE;
    if (!buffer || !length)
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    req.interface_index = iface->interface_index;
    req.pipe_id = pipe;
    req.length = length;
    ret = winusb_ioctl(iface, IOCTL_WINEUSB_READ_PIPE, &req, sizeof(req), buffer, length, &ret_len, overlapped);
    if (transferred && (!overlapped || ret))
        *transferred = ret_len;
    return ret;
}

/***********************************************************************
 *           WinUsb_WritePipe (winusb.@)
 */
BOOL WINAPI WinUsb_WritePipe(WINUSB_INTERFACE_HANDLE handle, UCHAR pipe, PUCHAR buffer, ULONG length,
        PULONG transferred, LPOVERLAPPED overlapped)
{
    struct winusb_interface *iface;
    struct wineusb_pipe_request req;
    DWORD ret_len = 0;
    BOOL ret;

    TRACE("(%p, %#x, %p, %lu, %p, %p)\n", handle, pipe, buffer, length, transferred, overlapped);

    if (!check_iface(handle, &iface))
        return FALSE;
    if (!buffer || !length)
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    if (overlapped)
    {
        FIXME("Overlapped pipe writes are not supported.\n");
        SetLastError(ERROR_NOT_SUPPORTED);
        return FALSE;
    }

    req.interface_index = iface->interface_index;
    req.pipe_id = pipe;
    req.length = length;
    ret = winusb_ioctl_in(iface, IOCTL_WINEUSB_WRITE_PIPE, &req, sizeof(req), buffer, length, &ret_len);
    if (transferred)
        *transferred = ret_len;
    return ret;
}

static BOOL pipe_ioctl(WINUSB_INTERFACE_HANDLE handle, DWORD code, UCHAR pipe)
{
    struct winusb_interface *iface;
    struct wineusb_pipe_request req;

    if (!check_iface(handle, &iface))
        return FALSE;
    req.interface_index = iface->interface_index;
    req.pipe_id = pipe;
    req.length = 0;
    return winusb_ioctl(iface, code, &req, sizeof(req), NULL, 0, NULL, NULL);
}

/***********************************************************************
 *           WinUsb_AbortPipe (winusb.@)
 */
BOOL WINAPI WinUsb_AbortPipe(WINUSB_INTERFACE_HANDLE handle, UCHAR pipe)
{
    TRACE("(%p, %#x)\n", handle, pipe);
    return pipe_ioctl(handle, IOCTL_WINEUSB_ABORT_PIPE, pipe);
}

/***********************************************************************
 *           WinUsb_FlushPipe (winusb.@)
 */
BOOL WINAPI WinUsb_FlushPipe(WINUSB_INTERFACE_HANDLE handle, UCHAR pipe)
{
    TRACE("(%p, %#x)\n", handle, pipe);
    return pipe_ioctl(handle, IOCTL_WINEUSB_FLUSH_PIPE, pipe);
}

/***********************************************************************
 *           WinUsb_ResetPipe (winusb.@)
 */
BOOL WINAPI WinUsb_ResetPipe(WINUSB_INTERFACE_HANDLE handle, UCHAR pipe)
{
    TRACE("(%p, %#x)\n", handle, pipe);
    return pipe_ioctl(handle, IOCTL_WINEUSB_RESET_PIPE, pipe);
}

/***********************************************************************
 *           WinUsb_GetCurrentAlternateSetting (winusb.@)
 */
BOOL WINAPI WinUsb_GetCurrentAlternateSetting(WINUSB_INTERFACE_HANDLE handle, PUCHAR setting)
{
    struct winusb_interface *iface;
    struct wineusb_alt_setting_request req;
    DWORD ret_len = 0;
    BOOL ret;

    TRACE("(%p, %p)\n", handle, setting);

    if (!check_iface(handle, &iface))
        return FALSE;
    if (!setting)
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    req.interface_index = iface->interface_index;
    req.alt_setting = 0;
    ret = winusb_ioctl(iface, IOCTL_WINEUSB_GET_ALT_SETTING, &req, sizeof(req), setting, sizeof(*setting), &ret_len, NULL);
    return ret;
}

/***********************************************************************
 *           WinUsb_SetCurrentAlternateSetting (winusb.@)
 */
BOOL WINAPI WinUsb_SetCurrentAlternateSetting(WINUSB_INTERFACE_HANDLE handle, UCHAR setting)
{
    struct winusb_interface *iface;
    struct wineusb_alt_setting_request req;

    TRACE("(%p, %u)\n", handle, setting);

    if (!check_iface(handle, &iface))
        return FALSE;
    req.interface_index = iface->interface_index;
    req.alt_setting = setting;
    return winusb_ioctl(iface, IOCTL_WINEUSB_SET_ALT_SETTING, &req, sizeof(req), NULL, 0, NULL, NULL);
}

/***********************************************************************
 *           WinUsb_GetPipePolicy (winusb.@)
 */
BOOL WINAPI WinUsb_GetPipePolicy(WINUSB_INTERFACE_HANDLE handle, UCHAR pipe, ULONG type,
        PULONG length, PVOID value)
{
    struct winusb_interface *iface;
    struct wineusb_policy_request req;
    DWORD ret_len = 0;
    BOOL ret;

    TRACE("(%p, %#x, %lu, %p, %p)\n", handle, pipe, type, length, value);

    if (!check_iface(handle, &iface))
        return FALSE;
    if (!length || (*length && !value))
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    req.interface_index = iface->interface_index;
    req.pipe_id = pipe;
    req.policy_type = type;
    req.length = *length;
    ret = winusb_ioctl(iface, IOCTL_WINEUSB_GET_PIPE_POLICY, &req, sizeof(req), value, *length, &ret_len, NULL);
    if (ret)
        *length = ret_len;
    return ret;
}

/***********************************************************************
 *           WinUsb_SetPipePolicy (winusb.@)
 */
BOOL WINAPI WinUsb_SetPipePolicy(WINUSB_INTERFACE_HANDLE handle, UCHAR pipe, ULONG type,
        ULONG length, PVOID value)
{
    struct winusb_interface *iface;
    struct wineusb_policy_request req;

    TRACE("(%p, %#x, %lu, %lu, %p)\n", handle, pipe, type, length, value);

    if (!check_iface(handle, &iface))
        return FALSE;
    if (length && !value)
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    req.interface_index = iface->interface_index;
    req.pipe_id = pipe;
    req.policy_type = type;
    req.length = length;
    return winusb_ioctl_in(iface, IOCTL_WINEUSB_SET_PIPE_POLICY, &req, sizeof(req), value, length, NULL);
}

/***********************************************************************
 *           WinUsb_GetPowerPolicy (winusb.@)
 */
BOOL WINAPI WinUsb_GetPowerPolicy(WINUSB_INTERFACE_HANDLE handle, ULONG type, PULONG length, PVOID value)
{
    struct winusb_interface *iface;
    struct wineusb_policy_request req;
    DWORD ret_len = 0;
    BOOL ret;

    TRACE("(%p, %lu, %p, %p)\n", handle, type, length, value);

    if (!check_iface(handle, &iface))
        return FALSE;
    if (!length || (*length && !value))
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    req.interface_index = iface->interface_index;
    req.pipe_id = 0;
    req.policy_type = type;
    req.length = *length;
    ret = winusb_ioctl(iface, IOCTL_WINEUSB_GET_POWER_POLICY, &req, sizeof(req), value, *length, &ret_len, NULL);
    if (ret)
        *length = ret_len;
    return ret;
}

/***********************************************************************
 *           WinUsb_SetPowerPolicy (winusb.@)
 */
BOOL WINAPI WinUsb_SetPowerPolicy(WINUSB_INTERFACE_HANDLE handle, ULONG type, ULONG length, PVOID value)
{
    struct winusb_interface *iface;
    struct wineusb_policy_request req;

    TRACE("(%p, %lu, %lu, %p)\n", handle, type, length, value);

    if (!check_iface(handle, &iface))
        return FALSE;
    if (length && !value)
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    req.interface_index = iface->interface_index;
    req.pipe_id = 0;
    req.policy_type = type;
    req.length = length;
    return winusb_ioctl_in(iface, IOCTL_WINEUSB_SET_POWER_POLICY, &req, sizeof(req), value, length, NULL);
}

/***********************************************************************
 *           WinUsb_QueryPipe (winusb.@)
 */
BOOL WINAPI WinUsb_QueryPipe(WINUSB_INTERFACE_HANDLE handle, UCHAR alt, UCHAR index,
        PWINUSB_PIPE_INFORMATION info)
{
    struct winusb_interface *iface;
    struct wineusb_query_pipe_request req;
    struct wineusb_pipe_info raw;
    BOOL ret;

    TRACE("(%p, %u, %u, %p)\n", handle, alt, index, info);

    if (!check_iface(handle, &iface))
        return FALSE;
    if (!info)
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    req.interface_index = iface->interface_index;
    req.alt_setting = alt;
    req.index = index;
    ret = winusb_ioctl(iface, IOCTL_WINEUSB_QUERY_PIPE, &req, sizeof(req), &raw, sizeof(raw), NULL, NULL);
    if (ret)
    {
        info->PipeType = raw.type;
        info->PipeId = raw.pipe_id;
        info->MaximumPacketSize = raw.max_packet_size;
        info->Interval = raw.interval;
    }
    return ret;
}

/***********************************************************************
 *           WinUsb_QueryInterfaceSettings (winusb.@)
 */
BOOL WINAPI WinUsb_QueryInterfaceSettings(WINUSB_INTERFACE_HANDLE handle, UCHAR alt,
        PUSB_INTERFACE_DESCRIPTOR desc)
{
    struct winusb_interface *iface;
    struct wineusb_alt_setting_request req;
    DWORD ret_len = 0;
    BOOL ret;

    TRACE("(%p, %u, %p)\n", handle, alt, desc);

    if (!check_iface(handle, &iface))
        return FALSE;
    if (!desc)
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    req.interface_index = iface->interface_index;
    req.alt_setting = alt;
    ret = winusb_ioctl(iface, IOCTL_WINEUSB_QUERY_INTERFACE_SETTINGS, &req, sizeof(req),
            desc, sizeof(*desc), &ret_len, NULL);
    return ret;
}

/***********************************************************************
 *           WinUsb_QueryDeviceInformation (winusb.@)
 */
BOOL WINAPI WinUsb_QueryDeviceInformation(WINUSB_INTERFACE_HANDLE handle, ULONG info_type,
        PULONG length, PVOID buffer)
{
    struct winusb_interface *iface;
    struct wineusb_device_info_request req;
    DWORD ret_len = 0;
    BOOL ret;

    TRACE("(%p, %lu, %p, %p)\n", handle, info_type, length, buffer);

    if (!check_iface(handle, &iface))
        return FALSE;
    if (!length || (*length && !buffer))
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    req.info_type = info_type;
    req.length = *length;
    ret = winusb_ioctl(iface, IOCTL_WINEUSB_QUERY_DEVICE_INFO, &req, sizeof(req), buffer, *length, &ret_len, NULL);
    if (ret)
        *length = ret_len;
    return ret;
}

/***********************************************************************
 *           WinUsb_GetOverlappedResult (winusb.@)
 */
BOOL WINAPI WinUsb_GetOverlappedResult(WINUSB_INTERFACE_HANDLE handle, LPOVERLAPPED overlapped,
        LPDWORD transferred, BOOL wait)
{
    struct winusb_interface *iface;

    TRACE("(%p, %p, %p, %d)\n", handle, overlapped, transferred, wait);

    if (!check_iface(handle, &iface))
        return FALSE;
    return GetOverlappedResult(iface->device, overlapped, transferred, wait);
}

/***********************************************************************
 *           WinUsb_GetAssociatedInterface (winusb.@)
 */
BOOL WINAPI WinUsb_GetAssociatedInterface(WINUSB_INTERFACE_HANDLE handle, UCHAR index,
        PWINUSB_INTERFACE_HANDLE assoc)
{
    struct winusb_interface *iface, *child;

    TRACE("(%p, %u, %p)\n", handle, index, assoc);

    if (!check_iface(handle, &iface))
        return FALSE;
    if (!assoc)
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    if (!(child = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*child))))
    {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
    /* FIXME: the real associated-interface number should come from the
     * configuration descriptor (interface association), not this offset. */
    child->device = iface->device;
    child->interface_index = iface->interface_index + index + 1;
    *assoc = child;
    return TRUE;
}
