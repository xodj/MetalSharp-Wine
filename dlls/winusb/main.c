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
#include <string.h>

#include "windef.h"
#include "winbase.h"
#include "winioctl.h"
#include "winusb.h"
#include "winioctl.h"
struct _MDL;
typedef struct _MDL *PMDL;
#include "ddk/usbiodef.h"
#include "ddk/usb.h"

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

/* Private IOCTL of wineusb.sys: the input and output buffers hold a URB followed by its data buffer. */
#define IOCTL_WINEUSB_SUBMIT_URB CTL_CODE(FILE_DEVICE_USB, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS)

struct winusb_interface
{
    HANDLE device;
};

/***********************************************************************
 *           WinUsb_Initialize (winusb.@)
 */
BOOL WINAPI WinUsb_Initialize(HANDLE device, PWINUSB_INTERFACE_HANDLE interface_handle)
{
    struct winusb_interface *iface;

    TRACE( "(%p, %p)\n", device, interface_handle );

    if (!device || device == INVALID_HANDLE_VALUE || !interface_handle)
    {
        SetLastError( ERROR_INVALID_PARAMETER );
        return FALSE;
    }

    if (!(iface = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*iface) )))
    {
        SetLastError( ERROR_NOT_ENOUGH_MEMORY );
        return FALSE;
    }
    iface->device = device;
    *interface_handle = iface;

    FIXME( "partial implementation: descriptors and transfers are not implemented\n" );
    return TRUE;
}

/***********************************************************************
 *           WinUsb_Free (winusb.@)
 */
BOOL WINAPI WinUsb_Free(WINUSB_INTERFACE_HANDLE handle)
{
    TRACE( "(%p)\n", handle );

    if (!handle)
    {
        SetLastError( ERROR_INVALID_HANDLE );
        return FALSE;
    }
    HeapFree( GetProcessHeap(), 0, handle );
    return TRUE;
}

/***********************************************************************
 *           WinUsb_GetDescriptor (winusb.@)
 */
BOOL WINAPI WinUsb_GetDescriptor(WINUSB_INTERFACE_HANDLE handle, UCHAR type, UCHAR index,
                                 USHORT language_id, PUCHAR buffer, ULONG buffer_length,
                                 PULONG length_transferred)
{
    struct winusb_interface *iface = handle;
    ULONG total = sizeof(URB) + buffer_length, returned = 0;
    URB *urb;
    BYTE *buf;

    TRACE( "(%p, %u, %u, %u, %p, %lu, %p)\n", handle, type, index, language_id, buffer,
           buffer_length, length_transferred );

    if (!handle || !buffer || !length_transferred)
    {
        SetLastError( ERROR_INVALID_PARAMETER );
        return FALSE;
    }
    *length_transferred = 0;
    if (!(buf = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, total )))
    {
        SetLastError( ERROR_NOT_ENOUGH_MEMORY );
        return FALSE;
    }
    urb = (URB *)buf;
    urb->UrbHeader.Length = sizeof(urb->UrbControlDescriptorRequest);
    urb->UrbHeader.Function = URB_FUNCTION_GET_DESCRIPTOR_FROM_DEVICE;
    urb->UrbControlDescriptorRequest.DescriptorType = type;
    urb->UrbControlDescriptorRequest.Index = index;
    urb->UrbControlDescriptorRequest.LanguageId = language_id;
    urb->UrbControlDescriptorRequest.TransferBufferLength = buffer_length;

    /* wineusb.sys points the URB data buffer at the bytes after the URB and completes the URB in place. */
    if (!DeviceIoControl( iface->device, IOCTL_WINEUSB_SUBMIT_URB, buf, total, buf, total, &returned, NULL ))
    {
        HeapFree( GetProcessHeap(), 0, buf );
        return FALSE;
    }
    if (urb->UrbHeader.Status != USBD_STATUS_SUCCESS)
    {
        HeapFree( GetProcessHeap(), 0, buf );
        SetLastError( ERROR_GEN_FAILURE );
        return FALSE;
    }
    *length_transferred = urb->UrbControlDescriptorRequest.TransferBufferLength < buffer_length
            ? urb->UrbControlDescriptorRequest.TransferBufferLength : buffer_length;
    memcpy( buffer, buf + sizeof(*urb), *length_transferred );
    HeapFree( GetProcessHeap(), 0, buf );
    return TRUE;
}

/***********************************************************************
 *           WinUsb_SetPipePolicy (winusb.@)
 */
BOOL WINAPI WinUsb_SetPipePolicy(WINUSB_INTERFACE_HANDLE handle, UCHAR pipe_id, ULONG policy_type,
                                 ULONG value_length, PVOID value)
{
    TRACE( "(%p, %u, %lu, %lu, %p)\n", handle, pipe_id, policy_type, value_length, value );

    if (!handle)
    {
        SetLastError( ERROR_INVALID_HANDLE );
        return FALSE;
    }

    FIXME( "policy %lu for pipe %u is not applied\n", policy_type, pipe_id );
    return TRUE;
}

/***********************************************************************
 *           WinUsb_ControlTransfer (winusb.@)
 */
BOOL WINAPI WinUsb_ControlTransfer(WINUSB_INTERFACE_HANDLE handle, WINUSB_SETUP_PACKET setup,
                                   PUCHAR buffer, ULONG buffer_length,
                                   PULONG length_transferred, LPOVERLAPPED overlapped)
{
    struct winusb_interface *iface = handle;
    BOOL is_in = (setup.RequestType & 0x80) != 0;
    ULONG total, returned = 0, i;
    URB *urb;
    BYTE *buf;

    TRACE( "(%p, %02x, %02x, %04x, %04x, %04x, %p, %lu, %p, %p)\n", handle, setup.RequestType,
           setup.Request, setup.Value, setup.Index, setup.Length, buffer, buffer_length,
           length_transferred, overlapped );

    if (!handle || !length_transferred || (!buffer && setup.Length) || buffer_length < setup.Length)
    {
        SetLastError( ERROR_INVALID_PARAMETER );
        return FALSE;
    }
    if (overlapped)
    {
        FIXME( "overlapped transfers are not implemented\n" );
        SetLastError( ERROR_NOT_SUPPORTED );
        return FALSE;
    }
    *length_transferred = 0;

    total = sizeof(URB) + setup.Length;
    if (!(buf = HeapAlloc( GetProcessHeap(), HEAP_ZERO_MEMORY, total )))
    {
        SetLastError( ERROR_NOT_ENOUGH_MEMORY );
        return FALSE;
    }
    urb = (URB *)buf;
    urb->UrbHeader.Length = sizeof(urb->UrbControlTransfer);
    urb->UrbHeader.Function = URB_FUNCTION_CONTROL_TRANSFER;
    urb->UrbControlTransfer.TransferFlags = is_in ? USBD_TRANSFER_DIRECTION_IN : 0;
    urb->UrbControlTransfer.TransferBufferLength = setup.Length;
    memcpy( urb->UrbControlTransfer.SetupPacket, &setup, sizeof(setup) );
    if (!is_in)
        memcpy( buf + sizeof(*urb), buffer, setup.Length );

    /* wineusb.sys points the URB data buffer at the bytes after the URB and completes the URB in place. */
    if (!DeviceIoControl( iface->device, IOCTL_WINEUSB_SUBMIT_URB, buf, total, buf, total, &returned, NULL ))
    {
        TRACE( "DeviceIoControl failed, error %lu.\n", GetLastError() );
        HeapFree( GetProcessHeap(), 0, buf );
        return FALSE;
    }
    if (urb->UrbHeader.Status != USBD_STATUS_SUCCESS)
    {
        TRACE( "URB status %#lx.\n", (unsigned long)urb->UrbHeader.Status );
        HeapFree( GetProcessHeap(), 0, buf );
        SetLastError( ERROR_GEN_FAILURE );
        return FALSE;
    }
    *length_transferred = urb->UrbControlTransfer.TransferBufferLength;
    if (is_in)
        memcpy( buffer, buf + sizeof(*urb), *length_transferred );
    TRACE( "ControlTransfer status %#x, transferred %lu bytes, data:", urb->UrbHeader.Status, *length_transferred );
    for (i = 0; is_in && i < *length_transferred && i < 32; i++)
        TRACE( " %02x", buffer[i] );
    TRACE( "\n" );
    HeapFree( GetProcessHeap(), 0, buf );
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
