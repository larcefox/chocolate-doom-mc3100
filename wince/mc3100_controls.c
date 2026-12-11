// Motorola MC3100 controls for Chocolate Doom, GPL-2.0-or-later.
#include <windows.h>
#include <math.h>
#include <stdlib.h>

#include "SDL.h"
#include "mc3100_controls.h"

#define SCAN_MASK 0xffff
#define SAMPLE_VALID 0x1000000
#define CALIBRATION_SAMPLES 8
#define TILT_DEAD_ZONE 5
#define TILT_FULL_SCALE 28

// WinCE 6 MC3100 ISTAPI32 uses 28 bytes. The sample slots for the
// accelerometer are at byte offsets 14, 16, and 18.
typedef union
{
    DWORD alignment[7];
    signed char bytes[28];
} ist_sample_t;

typedef DWORD (WINAPI *ist_open_fn)(LPCWSTR, HANDLE *);
typedef DWORD (WINAPI *ist_read_fn)(HANDLE, WORD, WORD, ist_sample_t *);
typedef DWORD (WINAPI *close_fn)(HANDLE);
typedef DWORD (WINAPI *scan_register_fn)(DWORD, BOOL, LPCWSTR, HANDLE *);
typedef DWORD (WINAPI *scan_status_fn)(DWORD *);

static HANDLE stop_workers;
static HANDLE tilt_thread;
static HANDLE scan_thread;
static LONG latest_sample;
static LONG scan_pressed;
static int scan_armed;
static int calibration_count;
static int rest_x;
static int rest_y;
static int rest_z;
static int pitch_scale;
static int filtered_x;
static int filtered_y;

static DWORD WINAPI SampleAccelerometer(void *unused)
{
    HMODULE ist_library = LoadLibraryW(L"ISTAPI32.dll");
    HANDLE device = INVALID_HANDLE_VALUE;
    ist_sample_t sample;
    DWORD result;
    ist_open_fn open = (ist_open_fn)GetProcAddress(ist_library, L"IST_Open");
    ist_read_fn read = (ist_read_fn)GetProcAddress(ist_library, L"IST_GetNewSample");
    close_fn close = (close_fn)GetProcAddress(ist_library, L"IST_Close");

    (void)unused;
    if (!open || !read || !close)
        goto exit;

    result = open(L"IST1:", &device);
    if (result != ERROR_SUCCESS || device == INVALID_HANDLE_VALUE)
        goto exit;

    do
    {
        ZeroMemory(&sample, sizeof(sample));
        // Sample sensor 0 in raw acceleration mode, as ISTOrientation does.
        result = read(device, 0, 8, &sample);
        if (result == ERROR_SUCCESS && sample.alignment[0] == sizeof(sample))
        {
            DWORD x = (unsigned char)sample.bytes[14];
            DWORD y = (unsigned char)sample.bytes[16];
            DWORD z = (unsigned char)sample.bytes[18];
            InterlockedExchange(&latest_sample, SAMPLE_VALID | (z << 16) | (y << 8) | x);
        }
        else
        {
            InterlockedExchange(&latest_sample, 0);
        }
    } while (WaitForSingleObject(stop_workers, 15) == WAIT_TIMEOUT);

    close(device);
exit:
    if (ist_library)
        FreeLibrary(ist_library);
    return 0;
}

static DWORD WINAPI SampleScanTrigger(void *unused)
{
    HMODULE rcm = LoadLibraryW(L"Rcm2Api32.dll");
    scan_register_fn register_scan =
        (scan_register_fn)GetProcAddress(rcm, L"RCM_RegisterTriggerEvent");
    close_fn deregister_scan =
        (close_fn)GetProcAddress(rcm, L"RCM_DeregisterTrigger");
    scan_status_fn get_status =
        (scan_status_fn)GetProcAddress(rcm, L"RCM_GetTriggerStatus");
    HANDLE registration = NULL;
    HANDLE events[2] = {stop_workers, NULL};
    DWORD event_count = 1;
    WCHAR name[48];

    (void)unused;
    if (!get_status)
        goto exit;

    wsprintfW(name, L"ChocolateDoomScan_%lu", GetCurrentProcessId());
    events[1] = CreateEventW(NULL, FALSE, FALSE, name);
    if (events[1] && register_scan && deregister_scan)
    {
        if (register_scan(SCAN_MASK, FALSE, name, &registration) == ERROR_SUCCESS)
            event_count = 2;
    }

    for (;;)
    {
        DWORD status = 0;
        DWORD result = get_status(&status);
        DWORD wait;

        InterlockedExchange(&scan_pressed,
                            result == ERROR_SUCCESS && (status & SCAN_MASK) != 0);
        wait = WaitForMultipleObjects(event_count, events, FALSE, 100);
        if (wait == WAIT_OBJECT_0 || wait == WAIT_FAILED)
            break;
    }

    if (event_count == 2)
        deregister_scan(registration);
    if (events[1])
        CloseHandle(events[1]);
exit:
    if (rcm)
        FreeLibrary(rcm);
    return 0;
}

static void ShutdownControls(void)
{
    HANDLE threads[2];
    DWORD count = 0;
    DWORD result = WAIT_OBJECT_0;

    if (tilt_thread)
        threads[count++] = tilt_thread;
    if (scan_thread)
        threads[count++] = scan_thread;
    if (count)
    {
        SetEvent(stop_workers);
        result = WaitForMultipleObjects(count, threads, TRUE, 500);
        while (count)
            CloseHandle(threads[--count]);
    }

    // Keep the event valid if a driver has not returned. Windows CE
    // releases the remaining handles when the process exits.
    if (stop_workers && result == WAIT_OBJECT_0)
        CloseHandle(stop_workers);
}

void MC3100_Init(void)
{
    stop_workers = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (stop_workers)
    {
        tilt_thread = CreateThread(NULL, 0, SampleAccelerometer, NULL, 0, NULL);
        scan_thread = CreateThread(NULL, 0, SampleScanTrigger, NULL, 0, NULL);
        atexit(ShutdownControls);
    }
}

void MC3100_Recenter(void)
{
    calibration_count = 0;
    rest_x = 0;
    rest_y = 0;
    rest_z = 0;
    pitch_scale = 0;
    filtered_x = 0;
    filtered_y = 0;
}

static int TiltAmount(int delta)
{
    int magnitude = abs(delta);

    if (magnitude <= TILT_DEAD_ZONE)
        return 0;

    magnitude = (magnitude - TILT_DEAD_ZONE) * 100
              / (TILT_FULL_SCALE - TILT_DEAD_ZONE);
    if (magnitude > 100)
        magnitude = 100;

    return delta < 0 ? -magnitude : magnitude;
}

static void ReadTilt(mc3100_input_t *input)
{
    LONG sample = InterlockedExchangeAdd(&latest_sample, 0);
    int x;
    int y;
    int z;

    if (!(sample & SAMPLE_VALID))
        return;

    x = (signed char)(sample & 0xff);
    y = (signed char)((sample >> 8) & 0xff);
    z = (signed char)((sample >> 16) & 0xff);

    if (calibration_count < CALIBRATION_SAMPLES)
    {
        rest_x += x;
        rest_y += y;
        rest_z += z;
        ++calibration_count;
        if (calibration_count == CALIBRATION_SAMPLES)
            pitch_scale = (int)sqrt((double)(rest_y * rest_y + rest_z * rest_z));
        return;
    }

    // Pitch changes the gravity vector in the screen's vertical/depth
    // plane. Project onto its tangent at the resting angle so that the
    // same input works with the screen upright or nearly horizontal.
    y = pitch_scale > 0 ? (z * rest_y - y * rest_z) / pitch_scale : 0;

    // Work in quarter units to smooth acceleration without truncating
    // small changes to zero on every sample.
    filtered_x = (filtered_x * 3 + x * 4 - rest_x * 4 / CALIBRATION_SAMPLES) / 4;
    filtered_y = (filtered_y * 3 + y * 4) / 4;
    input->turn = -TiltAmount(filtered_x / 4);
    input->forward = TiltAmount(filtered_y / 4);
}

void MC3100_ReadInput(int playing, mc3100_input_t *input)
{
    const int focus_flags = SDL_APPACTIVE | SDL_APPINPUTFOCUS;
    int held;

    *input = (mc3100_input_t){0};
    if (!playing || (SDL_GetAppState() & focus_flags) != focus_flags)
    {
        scan_armed = 0;
        return;
    }

    ReadTilt(input);

    held = InterlockedExchangeAdd(&scan_pressed, 0) != 0;
    input->fire = held && scan_armed;
    if (!held)
        scan_armed = 1;
}
