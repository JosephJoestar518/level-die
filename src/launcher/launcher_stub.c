// "Level Die Launcher.exe": starts launcher\launcher.py with the Python in launcher\python beside it, so players need nothing installed.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wchar.h>

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE previous, PWSTR arguments, int show)
{
    wchar_t folder[MAX_PATH], command[3 * MAX_PATH + 64];
    (void)instance, (void)previous, (void)arguments, (void)show;
    if (!GetModuleFileNameW(NULL, folder, MAX_PATH) || !wcsrchr(folder, L'\\'))
        return 1;
    *wcsrchr(folder, L'\\') = 0;
    swprintf(command, sizeof(command) / sizeof(*command), L"\"%ls\\launcher\\python\\pythonw.exe\" -I \"%ls\\launcher\\launcher.py\"", folder, folder);
    STARTUPINFOW start = {sizeof(start)};
    PROCESS_INFORMATION process;
    if (!CreateProcessW(NULL, command, NULL, NULL, FALSE, 0, NULL, folder, &start, &process))
    {
        MessageBoxW(NULL, L"The launcher folder is missing or incomplete. Keep this program in the folder it came in.", L"Level Die", MB_OK | MB_ICONERROR);
        return 1;
    }
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return 0;
}
