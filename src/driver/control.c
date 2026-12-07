#include <ntddk.h>
#include <wdf.h>
#include "identity.h"

/* Обработчик IOCTL на control-устройстве */
static VOID ControlEvtIoDeviceControl(
    WDFQUEUE Queue,
    WDFREQUEST Request,
    size_t OutputBufferLength,
    size_t InputBufferLength,
    ULONG IoControlCode)
{
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    size_t info = 0;

    UNREFERENCED_PARAMETER(Queue);
    UNREFERENCED_PARAMETER(InputBufferLength);
    UNREFERENCED_PARAMETER(OutputBufferLength);

    switch (IoControlCode) {
    case SPOOF_IOCTL_GET_PROFILE: {
        SPOOF_PROFILE *out = NULL;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID *)&out, NULL);
        if (NT_SUCCESS(status)) {
            if (OutputBufferLength < sizeof(*out)) {
                status = STATUS_BUFFER_TOO_SMALL;
            } else {
                /* Заполнение профиля */
                RtlZeroMemory(out, sizeof(*out));
                out->Version = SPOOF_PROFILE_VERSION;
                info = sizeof(*out);
            }
        }
        break;
    }
    case SPOOF_IOCTL_SET_PROFILE: {
        SPOOF_PROFILE *in = NULL;
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID *)&in, NULL);
        if (NT_SUCCESS(status)) {
            if (InputBufferLength < sizeof(*in)) {
                status = STATUS_BUFFER_TOO_SMALL;
            } else {
                info = 0;
            }
        }
        break;
    }
    case SPOOF_IOCTL_QUERY_EVENTS: {
        SPOOF_EVENT *out = NULL;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID *)&out, NULL);
        if (NT_SUCCESS(status)) {
            if (OutputBufferLength < sizeof(*out)) {
                status = STATUS_BUFFER_TOO_SMALL;
            } else {
                RtlZeroMemory(out, sizeof(*out));
                info = sizeof(*out);
            }
        }
        break;
    }
    case SPOOF_IOCTL_CLEAR_EVENTS: {
        status = STATUS_SUCCESS;
        info = 0;
        break;
    }
    case SPOOF_IOCTL_GET_STATS: {
        SPOOF_STATS *out = NULL;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID *)&out, NULL);
        if (NT_SUCCESS(status)) {
            if (OutputBufferLength < sizeof(*out)) {
                status = STATUS_BUFFER_TOO_SMALL;
            } else {
                RtlZeroMemory(out, sizeof(*out));
                info = sizeof(*out);
            }
        }
        break;
    }
    default:
        status = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    WdfRequestCompleteWithInformation(Request, status, info);
}

/* Создание control-устройства */
NTSTATUS ControlCreateDevice(WDFDRIVER Driver)
{
    NTSTATUS status;
    WDFDEVICE device = NULL;
    WDFDEVICE_INIT *deviceInit = NULL;
    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_IO_QUEUE_CONFIG queueConfig;
    WDFQUEUE queue = NULL;
    UNICODE_STRING deviceName;
    UNICODE_STRING symbolicLink;

    RtlInitUnicodeString(&deviceName, SPOOF_CTL_DEVICE);
    RtlInitUnicodeString(&symbolicLink, SPOOF_CTL_LINK);

    deviceInit = WdfControlDeviceInitAllocate(Driver, &SDDL_DEVOBJ_SYS_ALL_ADM_RWX_WORLD_RWX_RES_R);
    if (deviceInit == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    WdfDeviceInitSetDeviceType(deviceInit, FILE_DEVICE_UNKNOWN);
    WdfDeviceInitSetIoType(deviceInit, WdfDeviceIoBuffered);

    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    status = WdfDeviceCreate(&deviceInit, &attrs, &device);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = WdfDeviceCreateSymbolicLink(device, &symbolicLink);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_IO_QUEUE_CONFIG_INIT(&queueConfig, WdfIoQueueDispatchParallel);
    queueConfig.EvtIoDeviceControl = ControlEvtIoDeviceControl;
    queueConfig.PowerManaged = WdfFalse;

    status = WdfIoQueueCreate(device, &queueConfig, WDF_NO_OBJECT_ATTRIBUTES, &queue);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WdfControlFinishInitializing(device);
    return STATUS_SUCCESS;
}
