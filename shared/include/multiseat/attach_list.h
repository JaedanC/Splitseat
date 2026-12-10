/* Which devices the Multiseat filters (drivers/input, drivers/access) attach to.
 *
 * Always: Multiseat's own virtual devices (hardware ID contains VID_1209).
 * Also: the physical devices currently assigned to a seat, listed by the service as
 * REG_MULTI_SZ "AttachInstances" (device instance IDs, exact, any case) under the filter's
 * service key\Parameters. The list is read when a device stack is built, so the service
 * restarts a device after adding or removing it. Every other device is declined: its stack
 * is exactly as it would be without Multiseat (your own keyboard and mouse are never
 * filtered unless you assign them to a seat).
 *
 * The service empties the list when Multiseat turns off and when it starts, so after a
 * restart no physical device is filtered.
 *
 * Kernel-mode only (KMDF); one copy per driver (static functions). */
#pragma once

#define MS_ATTACH_LIST_VALUE L"AttachInstances"

#ifdef _KERNEL_MODE

/* TRUE if 'instanceId' (cch characters, not necessarily terminated) is in the service's
 * AttachInstances list. PASSIVE_LEVEL (AddDevice). */
static BOOLEAN MsAttachListed(_In_ WDFDRIVER driver, _In_reads_(cch) const WCHAR* instanceId, _In_ size_t cch)
{
    WDFKEY key = NULL;
    WDFMEMORY memory = NULL;
    BOOLEAN found = FALSE;
    DECLARE_CONST_UNICODE_STRING(valueName, MS_ATTACH_LIST_VALUE);
    UNICODE_STRING want;
    size_t bytes = 0;
    ULONG type = 0;
    NTSTATUS status;

    PAGED_CODE();
    while (cch && instanceId[cch - 1] == L'\0') --cch; /* property data includes the terminator */
    if (!cch || cch > 0x7FFF) return FALSE;
    want.Buffer = (PWCH)instanceId;
    want.Length = want.MaximumLength = (USHORT)(cch * sizeof(WCHAR));

    status = WdfDriverOpenParametersRegistryKey(driver, KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key);
    if (!NT_SUCCESS(status)) return FALSE;
    status = WdfRegistryQueryMemory(key, &valueName, PagedPool, WDF_NO_OBJECT_ATTRIBUTES, &memory, &type);
    if (NT_SUCCESS(status) && type == REG_MULTI_SZ) {
        const WCHAR* p = (const WCHAR*)WdfMemoryGetBuffer(memory, &bytes);
        const WCHAR* end = p + bytes / sizeof(WCHAR);
        while (p < end && *p && !found) {
            size_t len = 0;
            UNICODE_STRING entry;
            while (p + len < end && p[len]) ++len;
            if (len <= 0x7FFF) {
                entry.Buffer = (PWCH)p;
                entry.Length = entry.MaximumLength = (USHORT)(len * sizeof(WCHAR));
                found = RtlEqualUnicodeString(&entry, &want, TRUE);
            }
            p += len + 1;
        }
    }
    if (memory) WdfObjectDelete(memory);
    WdfRegistryClose(key);
    return found;
}

#endif /* _KERNEL_MODE */
