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
#include "winusb.h"
#include "winioctl.h"
struct _MDL;
typedef struct _MDL *PMDL;
#include "ddk/usbiodef.h"
#include "ddk/usb.h"

#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(winusb);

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
