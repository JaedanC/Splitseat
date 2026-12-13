/* Which devices the Multiseat filters (drivers/input, drivers/access) attach to.
 *
 * Always: Multiseat's own virtual devices (hardware ID contains VID_1209).
 * Also, while Multiseat is on: the physical devices assigned to a seat, plus the PC's own
 * keyboards and mice (for the KVM hotkey), listed by the service as REG_MULTI_SZ
 * "AttachInstances" (device instance IDs, exact, any case) under the filter's service
 * key\Parameters. The list is read when a device stack is built, so the service restarts a
 * device after adding or removing it. Every other device is declined: its stack is exactly as
 * it would be without Multiseat.
 *
 * The service empties the list when Multiseat turns off and when it starts, so after a
 * restart no physical device is filtered.
 *
 * Kernel-mode only (KMDF); one copy per driver (static functions). */
#pragma once

#define MS_ATTACH_LIST_VALUE L"AttachInstances"

/* An entry may contain one '*', matching any run of characters: a controller behind a wireless
 * adapter is listed as USB\VID_045E&PID_0B12&IG_00\*&00&000075F7F488ED7E, since the adapter's
 * pairing slot at the start of its instance ID changes each time it pairs. */

#ifdef _KERNEL_MODE

/* Case-insensitive match of 'id' against 'entry' (one optional '*'). */
static BOOLEAN MsAttachEntryMatches(_In_ const UNICODE_STRING* entry, _In_ const UNICODE_STRING* id)
{
    const USHORT n = entry->Length / sizeof(WCHAR), m = id->Length / sizeof(WCHAR);
    USHORT star = n, i;
    for (i = 0; i < n; ++i)
        if (entry->Buffer[i] == L'*') { star = i; break; }
    if (star == n) return RtlEqualUnicodeString(entry, id, TRUE);
    {
        const USHORT tail = (USHORT)(n - star - 1);
        if (m < star + tail) return FALSE;
        for (i = 0; i < star; ++i)
            if (RtlUpcaseUnicodeChar(entry->Buffer[i]) != RtlUpcaseUnicodeChar(id->Buffer[i])) return FALSE;
        for (i = 0; i < tail; ++i)
            if (RtlUpcaseUnicodeChar(entry->Buffer[star + 1 + i]) != RtlUpcaseUnicodeChar(id->Buffer[m - tail + i])) return FALSE;
        return TRUE;
    }
}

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
                found = MsAttachEntryMatches(&entry, &want);
            }
            p += len + 1;
        }
    }
    if (memory) WdfObjectDelete(memory);
    WdfRegistryClose(key);
    return found;
}

#endif /* _KERNEL_MODE */
