#include "rm.h"

/* ------------------------------------------------------------------------- */
/* Autostart: som administratör via Schemaläggaren (inget UAC-fönster vid inloggning),
   annars via HKCU\...\Run. */

/* Fail closed on junctions and custom writable ACLs inside Program Files.
   Only privileged owners and writers may control the path to an elevated image. */
static BOOL privileged_sid(PSID sid, PSID installerSid)
{
    return sid && (IsWellKnownSid(sid, WinBuiltinAdministratorsSid) ||
                   IsWellKnownSid(sid, WinLocalSystemSid) || EqualSid(sid, installerSid));
}

static BOOL protected_component(const WCHAR *path, PSID installerSid)
{
    HANDLE h = CreateFileW(path, READ_CONTROL | FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (h == INVALID_HANDLE_VALUE) return FALSE;
    BY_HANDLE_FILE_INFORMATION info;
    PSID owner = NULL;
    PACL acl = NULL;
    PSECURITY_DESCRIPTOR sd = NULL;
    BOOL ok = GetFileInformationByHandle(h, &info) &&
              !(info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
              GetSecurityInfo(h, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                              &owner, NULL, &acl, NULL, &sd) == ERROR_SUCCESS &&
              acl && privileged_sid(owner, installerSid);
    const DWORD unsafe = GENERIC_WRITE | GENERIC_ALL | WRITE_OWNER | WRITE_DAC | DELETE |
                         FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_WRITE_EA |
                         FILE_WRITE_ATTRIBUTES | FILE_DELETE_CHILD;
    for (DWORD i = 0; ok && i < acl->AceCount; i++) {
        ACE_HEADER *header = NULL;
        if (!GetAce(acl, i, (void **)&header)) { ok = FALSE; break; }
        if (header->AceFlags & INHERIT_ONLY_ACE) continue;
        if (header->AceType == ACCESS_DENIED_ACE_TYPE) continue;
        if (header->AceType != ACCESS_ALLOWED_ACE_TYPE) { ok = FALSE; break; }
        ACCESS_ALLOWED_ACE *ace = (ACCESS_ALLOWED_ACE *)header;
        if ((ace->Mask & unsafe) && !privileged_sid((PSID)&ace->SidStart, installerSid))
            ok = FALSE;
    }
    LocalFree(sd);
    CloseHandle(h);
    return ok;
}

BOOL protected_executable(const WCHAR *path)
{
    /* Windows SDK FOLDERID_ProgramFiles, kept local to avoid linking the full GUID table. */
    static const GUID programFiles = {0x905e63b6, 0xc1bf, 0x494e, {0xb2,0x9c,0x65,0xb7,0x32,0xd3,0xd2,0x1a}};
    WCHAR full[MAX_PATH], root[MAX_PATH];
    PWSTR known = NULL;
    if (!path || !*path || PathIsRelativeW(path) || wcsstr(path, L"..") ||
        FAILED(SHGetKnownFolderPath(&programFiles, 0, NULL, &known))) return FALSE;
    DWORD rootLen = GetFullPathNameW(known, MAX_PATH, root, NULL);
    CoTaskMemFree(known);
    DWORD len = GetFullPathNameW(path, MAX_PATH, full, NULL);
    if (!rootLen || rootLen >= MAX_PATH || !len || len >= MAX_PATH || len <= rootLen ||
        CompareStringOrdinal(full, rootLen, root, rootLen, TRUE) != CSTR_EQUAL ||
        full[rootLen] != L'\\' || !full[rootLen + 1]) return FALSE;
    PSID installerSid = NULL;
    /* NT SERVICE\TrustedInstaller */
    if (!ConvertStringSidToSidW(L"S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464",
                                &installerSid)) return FALSE;
    BOOL ok = TRUE;
    for (DWORD i = rootLen; ok && i <= len; i++) {
        if (full[i] && full[i] != L'\\') continue;
        WCHAR saved = full[i];
        full[i] = 0;
        ok = protected_component(full, installerSid);
        full[i] = saved;
    }
    LocalFree(installerSid);
    return ok;
}

static BOOL task_starts_this_copy(IRegisteredTask *task)
{
    ITaskDefinition *definition = NULL;
    IActionCollection *actions = NULL;
    IAction *action = NULL;
    IExecAction *exec = NULL;
    BSTR command = NULL;
    LONG count = 0;
    BOOL matches = SUCCEEDED(IRegisteredTask_get_Definition(task, &definition)) &&
        SUCCEEDED(ITaskDefinition_get_Actions(definition, &actions)) &&
        SUCCEEDED(IActionCollection_get_Count(actions, &count)) && count == 1 &&
        SUCCEEDED(IActionCollection_get_Item(actions, 1, &action)) &&
        SUCCEEDED(IAction_QueryInterface(action, &IID_IExecAction, (void **)&exec)) &&
        SUCCEEDED(IExecAction_get_Path(exec, &command)) && command;
    if (matches) {
        PathUnquoteSpacesW(command);
        matches = CompareStringOrdinal(command, -1, g_exePath, -1, TRUE) == CSTR_EQUAL;
    }
    SysFreeString(command);
    if (exec) IExecAction_Release(exec);
    if (action) IAction_Release(action);
    if (actions) IActionCollection_Release(actions);
    if (definition) ITaskDefinition_Release(definition);
    return matches;
}


enum TaskOperation { TASK_QUERY_NAMED, TASK_MATCH_EXEC, TASK_REMOVE_NAMED, TASK_REGISTER_NAMED };

static HRESULT scheduler_task(enum TaskOperation op, const WCHAR *name, const WCHAR *xml)
{
    HRESULT init = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    if (FAILED(init) && init != RPC_E_CHANGED_MODE) return init;
    ITaskService *service = NULL;
    ITaskFolder *folder = NULL;
    IRegisteredTask *task = NULL;
    VARIANT empty;
    VariantInit(&empty);
    BSTR root = SysAllocString(L"\\");
    BSTR taskName = SysAllocString(name);
    BSTR definition = xml ? SysAllocString(xml) : NULL;
    HRESULT hr = E_OUTOFMEMORY;
    if (root && taskName && (!xml || definition))
        hr = CoCreateInstance(&CLSID_TaskScheduler, NULL, CLSCTX_INPROC_SERVER,
                              &IID_ITaskService, (void **)&service);
    if (SUCCEEDED(hr)) hr = ITaskService_Connect(service, empty, empty, empty, empty);
    if (SUCCEEDED(hr)) hr = ITaskService_GetFolder(service, root, &folder);
    if (SUCCEEDED(hr)) {
        switch (op) {
        case TASK_QUERY_NAMED: hr = ITaskFolder_GetTask(folder, taskName, &task); break;
        case TASK_MATCH_EXEC:
            hr = ITaskFolder_GetTask(folder, taskName, &task);
            if (SUCCEEDED(hr) && !task_starts_this_copy(task)) hr = S_FALSE;
            break;
        case TASK_REMOVE_NAMED: hr = ITaskFolder_DeleteTask(folder, taskName, 0); break;
        case TASK_REGISTER_NAMED:
            hr = ITaskFolder_RegisterTask(folder, taskName, definition, TASK_CREATE_OR_UPDATE,
                                          empty, empty, TASK_LOGON_INTERACTIVE_TOKEN, empty, &task);
            break;
        }
    }
    if (task) IRegisteredTask_Release(task);
    if (folder) ITaskFolder_Release(folder);
    if (service) ITaskService_Release(service);
    SysFreeString(definition);
    SysFreeString(taskName);
    SysFreeString(root);
    if (SUCCEEDED(init)) CoUninitialize();
    return hr;
}

static BOOL session_account(WCHAR *user, size_t cap)
{
    WCHAR *name = NULL, *domain = NULL;
    DWORD bytes;
    BOOL ok = WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, WTS_CURRENT_SESSION,
                                          WTSUserName, &name, &bytes) && name && *name &&
              WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, WTS_CURRENT_SESSION,
                                          WTSDomainName, &domain, &bytes) && domain;
    if (ok) {
        int n = _snwprintf(user, cap, L"%ls%ls%ls", domain, *domain ? L"\\" : L"", name);
        ok = n > 0 && (size_t)n < cap;
        if (!ok) user[0] = 0;
    }
    if (domain) WTSFreeMemory(domain);
    if (name) WTSFreeMemory(name);
    return ok;
}

static BOOL task_create(void)
{
    WCHAR user[512], escapedUser[2560], exe[MAX_PATH * 5], xml[8192];
    if (!session_account(user, 512) || !xml_escape(user, escapedUser, 2560) ||
        !xml_escape(g_exePath, exe, MAX_PATH * 5)) return FALSE;
    int n = _snwprintf(xml, 8192,
        L"<?xml version=\"1.0\" encoding=\"UTF-16\"?>\r\n"
        L"<Task version=\"1.2\" xmlns=\"http://schemas.microsoft.com/windows/2004/02/mit/task\">\r\n"
        L"  <RegistrationInfo><Description>ResourceMonitor i aktivitetsfältet</Description></RegistrationInfo>\r\n"
        L"  <Triggers><LogonTrigger><Enabled>true</Enabled><UserId>%ls</UserId><Delay>PT3S</Delay></LogonTrigger></Triggers>\r\n"
        L"  <Principals><Principal id=\"Author\"><UserId>%ls</UserId><LogonType>InteractiveToken</LogonType>"
        L"<RunLevel>HighestAvailable</RunLevel></Principal></Principals>\r\n"
        L"  <Settings><MultipleInstancesPolicy>IgnoreNew</MultipleInstancesPolicy>"
        L"<DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries><StopIfGoingOnBatteries>false</StopIfGoingOnBatteries>"
        L"<AllowHardTerminate>true</AllowHardTerminate><StartWhenAvailable>false</StartWhenAvailable>"
        L"<RunOnlyIfNetworkAvailable>false</RunOnlyIfNetworkAvailable>"
        L"<IdleSettings><StopOnIdleEnd>false</StopOnIdleEnd><RestartOnIdle>false</RestartOnIdle></IdleSettings>"
        L"<AllowStartOnDemand>true</AllowStartOnDemand><Enabled>true</Enabled><Hidden>false</Hidden>"
        L"<RunOnlyIfIdle>false</RunOnlyIfIdle><WakeToRun>false</WakeToRun>"
        L"<ExecutionTimeLimit>PT0S</ExecutionTimeLimit><Priority>5</Priority></Settings>\r\n"
        L"  <Actions Context=\"Author\"><Exec><Command>\"%ls\"</Command><Arguments>" ARG_ADMIN L"</Arguments></Exec></Actions>\r\n"
        L"</Task>\r\n", escapedUser, escapedUser, exe);
    return n > 0 && n < 8192 && SUCCEEDED(scheduler_task(TASK_REGISTER_NAMED, TASK_NAME, xml));
}

/* Under alternate-credential UAC, HKCU belongs to the administrator. Resolve
   the logged-in session's account just as we do for the scheduled task. */
static LONG session_run_key(REGSAM access, BOOL create, HKEY *key)
{
    WCHAR user[512], domain[256], path[512];
    BYTE sid[SECURITY_MAX_SID_SIZE];
    DWORD sidSize = sizeof sid, domainSize = 256;
    SID_NAME_USE use;
    LPWSTR sidString = NULL;
    if (!session_account(user, 512) ||
        !LookupAccountNameW(NULL, user, sid, &sidSize, domain, &domainSize, &use) ||
        !ConvertSidToStringSidW(sid, &sidString)) return ERROR_NO_SUCH_USER;
    int n = _snwprintf(path, 512, L"%ls\\" REG_RUN_KEY, sidString);
    LocalFree(sidString);
    if (n <= 0 || n >= 512) return ERROR_INVALID_NAME;
    if (create)
        return RegCreateKeyExW(HKEY_USERS, path, 0, NULL, 0, access, NULL, key, NULL);
    return RegOpenKeyExW(HKEY_USERS, path, 0, access, key);
}

static BOOL run_value_exists(void)
{
    HKEY key;
    if (session_run_key(KEY_QUERY_VALUE, FALSE, &key) != ERROR_SUCCESS) return FALSE;
    LONG rc = RegGetValueW(key, NULL, REG_RUN_NAME, RRF_RT_REG_SZ, NULL, NULL, NULL);
    RegCloseKey(key);
    return rc == ERROR_SUCCESS;
}

static BOOL run_starts_this_copy(void)
{
    HKEY key;
    if (session_run_key(KEY_QUERY_VALUE, FALSE, &key) != ERROR_SUCCESS) return FALSE;
    WCHAR command[MAX_PATH + 32];
    DWORD bytes = sizeof command;
    LONG rc = RegGetValueW(key, NULL, REG_RUN_NAME, RRF_RT_REG_SZ, NULL, command, &bytes);
    RegCloseKey(key);
    if (rc != ERROR_SUCCESS) return FALSE;
    int argc = 0;
    WCHAR **argv = CommandLineToArgvW(command, &argc);
    BOOL same = argv && argc >= 1 && CompareStringOrdinal(argv[0], -1, g_exePath, -1, TRUE) == CSTR_EQUAL;
    LocalFree(argv);
    return same;
}

static BOOL run_value_set(BOOL on)
{
    HKEY key;
    LONG rc = session_run_key(KEY_SET_VALUE, on, &key);
    if (rc != ERROR_SUCCESS) return !on && rc == ERROR_FILE_NOT_FOUND;
    if (on) {
        WCHAR cmd[MAX_PATH + 32];
        int n = _snwprintf(cmd, MAX_PATH + 32, L"\"%ls\" " ARG_RUN_KEY, g_exePath);
        rc = n > 0 && n < MAX_PATH + 32 ?
             RegSetValueExW(key, REG_RUN_NAME, 0, REG_SZ, (const BYTE *)cmd, (DWORD)((n + 1) * sizeof(WCHAR))) :
             ERROR_INVALID_DATA;
    } else {
        rc = RegDeleteValueW(key, REG_RUN_NAME);
        if (rc == ERROR_FILE_NOT_FOUND) rc = ERROR_SUCCESS;
    }
    RegCloseKey(key);
    return rc == ERROR_SUCCESS;
}

static BOOL g_taskExists;

BOOL autostart_enabled(void)
{
    return g_taskExists || run_value_exists();
}

static BOOL remove_task(void)
{
    HRESULT hr = scheduler_task(TASK_QUERY_NAMED, TASK_NAME, NULL);
    if (SUCCEEDED(hr)) hr = scheduler_task(TASK_REMOVE_NAMED, TASK_NAME, NULL);
    g_taskExists = FAILED(hr) && hr != HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
    return !g_taskExists;
}

BOOL autostart_set(BOOL on)
{
    if (on && g_elevated && protected_executable(g_exePath)) {
        if (!task_create()) return FALSE;
        g_taskExists = TRUE;
        return run_value_set(FALSE);
    }
    /* Remove obsolete elevated tasks before changing the Run entry. */
    BOOL removed = remove_task();
    if (on && !removed) return FALSE;
    return run_value_set(on) && removed;
}

/* Autostart under det gamla namnet (Resursmatare) flyttas till ResourceMonitor */
static void migrate_old_autostart(void)
{
    HKEY key = NULL;
    BOOL oldRun = session_run_key(KEY_QUERY_VALUE | KEY_SET_VALUE, FALSE, &key) == ERROR_SUCCESS &&
        RegGetValueW(key, NULL, OLD_NAME, RRF_RT_REG_SZ, NULL, NULL, NULL) == ERROR_SUCCESS;
    BOOL oldTask = g_elevated && SUCCEEDED(scheduler_task(TASK_QUERY_NAMED, OLD_NAME, NULL));
    if ((oldRun || oldTask) && autostart_set(TRUE)) {
        if (oldRun) RegDeleteValueW(key, OLD_NAME);
        if (oldTask) scheduler_task(TASK_REMOVE_NAMED, OLD_NAME, NULL);
        diag("Autostart flyttad från det gamla namnet");
    }
    if (key) RegCloseKey(key);
}

void autostart_init(void)
{
    /* Autostartstatus (läses efter att mätaren syns).
       Har autostart redan valts utan adminrättigheter och vi nu är admin: flytta den till Schemaläggaren. */
    g_taskExists = SUCCEEDED(scheduler_task(TASK_QUERY_NAMED, TASK_NAME, NULL));
    if (g_elevated && ((!g_taskExists && run_starts_this_copy()) || (g_taskExists && !protected_executable(g_exePath) &&
                        scheduler_task(TASK_MATCH_EXEC, TASK_NAME, NULL) == S_OK)))
        autostart_set(TRUE);
    migrate_old_autostart();
}
