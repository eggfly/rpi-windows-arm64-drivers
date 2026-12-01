/* SPDX-License-Identifier: MIT */
/*
 * dwc2hcd: optional power-on of the BCM2712 "USB" firmware power domain from
 * Windows, through the VideoCore mailbox service Pi5Mailbox.sys.
 *
 * Pi5Mailbox owns the firmware mailbox until reboot; nobody else may touch
 * the mailbox registers (a second user would desynchronise the FIFOs and
 * Pi5Mailbox would fault itself, taking the RTC and display queries with
 * it). Pi5Mailbox's stock interface has no power-domain operation, so this
 * needs the small Pi5Mailbox extension in ../pi5mailbox-power/ (IOCTL
 * 0x854, device id 3 only). Without it the IOCTL fails with
 * STATUS_INVALID_DEVICE_REQUEST and the driver leaves the hardware alone.
 *
 * Used only when Parameters\PowerOnViaMailbox = 1 and this start is allowed
 * to touch the hardware. Safety: the IOCTL is synchronous inside Pi5Mailbox
 * with its own 5 s lock timeout and transport timeout; this side waits at
 * most DWC2_MBOX_WAIT_S and then gives up without touching MMIO (the wait
 * block is leaked on purpose so a late completion cannot write freed
 * memory).
 *
 * Copyright (c) 2026 rpi-windows-arm64-drivers contributors.
 */

#include "dwc2hcd.h"

/* Must match pi5mailbox-power/pi5-mailbox-power.patch. */
#define IOCTL_PI5_MAILBOX_POWER_CONTROL CTL_CODE(FILE_DEVICE_UNKNOWN, 0x854, METHOD_BUFFERED, FILE_READ_DATA | FILE_WRITE_DATA)
#define PI5_MAILBOX_POWER_SET   1u
#define PI5_MAILBOX_POWER_GET   2u
#define PI5_MAILBOX_POWER_USB   3u      /* firmware device id "USB HCD" */

typedef struct {
    ULONG Version, Operation, Id, Value;
} DWC2_MBOX_REQ;

typedef struct {
    KEVENT          Event;
    IO_STATUS_BLOCK Iosb;
    DWC2_MBOX_REQ   In;
    DWC2_MBOX_REQ   Out;
} DWC2_MBOX_WAIT;

#define DWC2_MBOX_WAIT_S        15

static NTSTATUS
Dwc2MailboxCall(_In_ PDWC2_DEVICE Dev, _In_ PDEVICE_OBJECT Target, _In_ PFILE_OBJECT File, _In_ ULONG Operation, _In_ ULONG Value,
                _Out_ PULONG Result)
{
    DWC2_MBOX_WAIT *w;
    PIRP irp;
    PIO_STACK_LOCATION sp;
    LARGE_INTEGER timeout;
    NTSTATUS status;

    *Result = MAXULONG;
    w = (DWC2_MBOX_WAIT *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*w), DWC2_POOL_TAG);
    if (w == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    KeInitializeEvent(&w->Event, NotificationEvent, FALSE);
    w->In.Version = 1;
    w->In.Operation = Operation;
    w->In.Id = PI5_MAILBOX_POWER_USB;
    w->In.Value = Value;
    irp = IoBuildDeviceIoControlRequest(IOCTL_PI5_MAILBOX_POWER_CONTROL, Target, &w->In, sizeof(w->In),
                                        &w->Out, sizeof(w->Out), FALSE, &w->Event, &w->Iosb);
    if (irp == NULL) {
        ExFreePoolWithTag(w, DWC2_POOL_TAG);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    sp = IoGetNextIrpStackLocation(irp);
    sp->FileObject = File;
    status = IoCallDriver(Target, irp);
    if (status == STATUS_PENDING) {
        timeout.QuadPart = -10000000LL * DWC2_MBOX_WAIT_S;
        if (KeWaitForSingleObject(&w->Event, Executive, KernelMode, FALSE, &timeout) == STATUS_TIMEOUT) {
            /* keep w allocated (parked in the device context, never freed): the IRP may still complete into it */
            Dev->MboxLeakedWait = w;
            return STATUS_IO_TIMEOUT;
        }
        status = w->Iosb.Status;
    }
    if (NT_SUCCESS(status) && w->Iosb.Information >= sizeof(w->Out)) {
        *Result = w->Out.Value;
    } else if (NT_SUCCESS(status)) {
        status = STATUS_DEVICE_PROTOCOL_ERROR;
    }
    ExFreePoolWithTag(w, DWC2_POOL_TAG);
    return status;
}

/*
 * PASSIVE_LEVEL, D0Entry, before the first register access. Returns
 * STATUS_SUCCESS only if the firmware reports the domain on.
 * Diagnostics: DiagMboxPower = status of SET, DiagMboxState = last GET value,
 * DiagMboxPolls = number of GETs.
 */
NTSTATUS
Dwc2PowerOnViaMailbox(_In_ PDWC2_DEVICE Dev)
{
    UNICODE_STRING name;
    PFILE_OBJECT file = NULL;
    PDEVICE_OBJECT target = NULL;
    ULONG state = MAXULONG, i;
    LARGE_INTEGER delay;
    NTSTATUS status;

    RtlInitUnicodeString(&name, L"\\Device\\Pi5Mailbox");
    /* at boot Pi5Mailbox may start after us: wait up to MailboxOpenWaitMs (0 = no wait) */
    for (i = 0;; i++) {
        status = IoGetDeviceObjectPointer(&name, FILE_READ_DATA | FILE_WRITE_DATA, &file, &target);
        if (NT_SUCCESS(status) || (i + 1) * 250 > Dev->MailboxOpenWaitMs) {
            break;
        }
        delay.QuadPart = -10000LL * 250;
        (VOID)KeDelayExecutionThread(KernelMode, FALSE, &delay);
    }
    if (!NT_SUCCESS(status)) {
        Dev->MboxPowerStatus = (ULONG)status;
        return status;
    }

    /* already on (firmware or an earlier start)? */
    status = Dwc2MailboxCall(Dev, target, file, PI5_MAILBOX_POWER_GET, 0, &state);
    Dev->MboxPolls = 1;
    if (NT_SUCCESS(status) && (state & 3) == 1) {
        Dev->MboxPowerStatus = 0;
        Dev->MboxState = state;
        ObDereferenceObject(file);
        return STATUS_SUCCESS;
    }
    if (status == STATUS_IO_TIMEOUT) {
        goto out;   /* do not send a second request into a stuck service */
    }

    /* Linux style: state = on, no "wait" bit; then poll the state. */
    status = Dwc2MailboxCall(Dev, target, file, PI5_MAILBOX_POWER_SET, 1, &state);
    Dev->MboxPowerStatus = (ULONG)status;
    if (!NT_SUCCESS(status)) {
        goto out;
    }
    for (i = 0; i < 20; i++) {
        if ((state & 3) == 1) {
            break;
        }
        delay.QuadPart = -10000LL * 50;     /* 50 ms */
        (VOID)KeDelayExecutionThread(KernelMode, FALSE, &delay);
        status = Dwc2MailboxCall(Dev, target, file, PI5_MAILBOX_POWER_GET, 0, &state);
        Dev->MboxPolls++;
        if (!NT_SUCCESS(status)) {
            goto out;
        }
    }
    status = ((state & 3) == 1) ? STATUS_SUCCESS : STATUS_DEVICE_POWER_FAILURE;
    /*
     * BCM2712 firmware answers GET_POWER_STATE(3) with 0 even after an
     * accepted SET (observed 2026-12-01); Linux never reads it back.
     * MailboxIgnoreState=1: trust the accepted SET, wait, and let the guarded
     * GSNPSID read decide (hw.c).
     */
    if (!NT_SUCCESS(status) && Dev->MailboxIgnoreState) {
        delay.QuadPart = -10000LL * 100;
        (VOID)KeDelayExecutionThread(KernelMode, FALSE, &delay);
        Dev->MboxIgnored = 1;
        status = STATUS_SUCCESS;
    }

out:
    Dev->MboxState = state;
    if (!NT_SUCCESS(status) && Dev->MboxPowerStatus == 0) {
        Dev->MboxPowerStatus = (ULONG)status;
    }
    ObDereferenceObject(file);
    return status;
}
