// color_probe.cpp -- does QDC_GET_ADVANCED_COLOR_INFO answer here, and with what?
//
// The tray window wants to say "10-bit RGB" instead of guessing 8-bit from the cable. The only
// public place that holds the bit depth and colour format of a live path is the advanced-colour
// device-info query, so before the UI is built on it, the query is measured: the return code, the
// flag bits and the two values, for every active target on this machine (real panels and LinkLock's
// own monitors alike). It changes no display and talks to no driver.
//
// build: build\build-probes.ps1, run: out\color_probe.exe

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>

static const char* EncName(DISPLAYCONFIG_COLOR_ENCODING e)
{
    switch (e)
    {
    case DISPLAYCONFIG_COLOR_ENCODING_RGB:       return "RGB";
    case DISPLAYCONFIG_COLOR_ENCODING_YCBCR444:  return "YCBCR444";
    case DISPLAYCONFIG_COLOR_ENCODING_YCBCR422:  return "YCBCR422";
    case DISPLAYCONFIG_COLOR_ENCODING_YCBCR420:  return "YCBCR420";
    case DISPLAYCONFIG_COLOR_ENCODING_INTENSITY: return "INTENSITY";
    default:                                     return "?";
    }
}

int main(void)
{
    // Unbuffered: when a probe dies the buffered output is lost, and "no output" reads as "it never
    // started".
    setvbuf(stdout, nullptr, _IONBF, 0);
    UINT32 count = 0, pathCount = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &count, &pathCount) != ERROR_SUCCESS)
    {
        printf("GetDisplayConfigBufferSizes failed\n");
        return 1;
    }
    printf("buffers: %u paths, %u modes\n", count, pathCount);
    DISPLAYCONFIG_PATH_INFO* paths = new DISPLAYCONFIG_PATH_INFO[count];
    DISPLAYCONFIG_MODE_INFO* modes = new DISPLAYCONFIG_MODE_INFO[pathCount];
    printf("allocated\n");
    LONG rc = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &count, paths, &pathCount, modes, nullptr);
    if (rc != ERROR_SUCCESS) { printf("QueryDisplayConfig: %ld\n", rc); return 1; }

    printf("sizeof(DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO) = %u\n",
           (unsigned)sizeof(DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO));
    // Three shapes, because the only way to know which one this build of Windows answers is to ask:
    // the v1 query at its own size, the v1 query at the size before the colour fields were added,
    // and the Windows 11 v2 query, which also names the colour mode.
    for (UINT32 i = 0; i < count; i++)
    {
        const UINT32 id = paths[i].targetInfo.id;
        printf("t=%-10u", id);
        for (int which = 0; which < 3; which++)
        {
            DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO ci = {};
            DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO_2 c2 = {};
            LONG r;
            if (which == 0)
            {
                ci.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO;
                ci.header.size = sizeof(ci);
                ci.header.adapterId = paths[i].targetInfo.adapterId;   // a zero adapter id is refused with 87
        ci.header.id = id;
                r = DisplayConfigGetDeviceInfo(&ci.header);
            }
            else if (which == 1)
            {
                ci.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO;
                ci.header.size = 28;                      // header + flags, no colour fields
                ci.header.adapterId = paths[i].targetInfo.adapterId;   // a zero adapter id is refused with 87
        ci.header.id = id;
                r = DisplayConfigGetDeviceInfo(&ci.header);
            }
            else
            {
                c2.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO_2;
                c2.header.size = sizeof(c2);
                c2.header.adapterId = paths[i].targetInfo.adapterId;
                c2.header.id = id;
                r = DisplayConfigGetDeviceInfo(&c2.header);
            }
            if (which == 2)
            {
                printf(" | v2 rc=%-4ld bits=%u enc=%-10s activeMode=%d hdrSup=%u hdrOn=%u",
                       r, c2.bitsPerColorChannel, EncName(c2.colorEncoding), (int)c2.activeColorMode,
                       (unsigned)c2.highDynamicRangeSupported, (unsigned)c2.highDynamicRangeUserEnabled);
            }
            else
            {
                printf(" | v%d rc=%-4ld bits=%u enc=%-10s flags=0x%08x",
                       which + 1, r, ci.bitsPerColorChannel, EncName(ci.colorEncoding), ci.value);
            }
        }
        printf("\n");
    }

    // Controls: read-only device-info queries of the same shape. If these answer and the
    // advanced-colour ones do not, the packet is right and this Windows simply declines colour
    // depth for these paths - which the app must then leave blank instead of inventing.
    printf("-- controls on t=%u --\n", paths[0].targetInfo.id);
    struct { const char* what; DISPLAYCONFIG_DEVICE_INFO_TYPE type; UINT32 size; } q[] = {
        { "target name",   DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME,
          sizeof(DISPLAYCONFIG_TARGET_DEVICE_NAME) },
        { "target base",   DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_BASE_TYPE,
          sizeof(DISPLAYCONFIG_TARGET_BASE_TYPE) },
        { "sdr white",     DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL,
          sizeof(DISPLAYCONFIG_SDR_WHITE_LEVEL) },
        { "adv colour v1", DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO,
          sizeof(DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO) },
    };
    for (auto& one : q)
    {
        // The buffer has to be as large as the declared size: a header-only buffer plus a full
        // struct size makes the OS answer 87 and that looks like a declined query.
        unsigned char raw[600] = {};
        DISPLAYCONFIG_DEVICE_INFO_HEADER* h = (DISPLAYCONFIG_DEVICE_INFO_HEADER*)raw;
        h->type = one.type;
        h->size = one.size;
        h->adapterId = paths[0].targetInfo.adapterId;
        h->id = paths[0].targetInfo.id;
        LONG r = DisplayConfigGetDeviceInfo(h);
        printf("  %-14s rc=%-4ld", one.what, r);
        if (one.type == DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL && r == ERROR_SUCCESS)
        {
            printf(" whiteLevel=%u", ((DISPLAYCONFIG_SDR_WHITE_LEVEL*)raw)->SDRWhiteLevel);
        }
        if (one.type == DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_BASE_TYPE && r == ERROR_SUCCESS)
        {
            printf(" baseType=%u", ((DISPLAYCONFIG_TARGET_BASE_TYPE*)raw)->baseOutputTechnology);
        }
        printf("\n");
    }
    delete[] paths;
    delete[] modes;
    return 0;
}
