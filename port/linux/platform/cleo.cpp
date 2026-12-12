// CLEO .cs scripts for the port: see cleo.h. The design follows the PS2
// recompiled port's CLEO layer: a script is a private thread, game commands go
// to the game's own handler, CLEO's extra commands run here, and anything not
// implemented stops that one script with a log line.
#include "cleo.h"

#include "platform.h"

#include "Control/commands.h"
#include "Control/script.h"
#include "Core/Pools.h"
#include "Core/Timer.h"
#include "Core/player.h"
#include "FrontEnd/hud.h"
#include "ModelInfo/ModelInfo.h"
#include "ModelInfo/VehicleModelInfo.h"
#include "Objects/CutsceneObject.h"
#include "Peds/copped.h"
#include "Peds/Ped.h"
#include "Peds/PlayerPed.h"
#include "Text/messages.h"
#include "Text/text.h"
#include "Vehicles/Vehicle.h"
#include "Vehicles/handlingMgr.h"

#include <dirent.h>
#include <errno.h>
#include <math.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <map>
#include <string>
#include <vector>

// the compat header renames these to the port's own; this file is not the game
#undef fopen
#undef fclose
#undef fread
#undef fwrite
#undef fseek
#undef ftell
#undef fgets
#undef fputs
#undef feof
#undef access

namespace {

const int kMaxThreads = 48;
const int kMaxOpenFiles = 12;
const int kMaxCalls = 12;
const int kMaxFileBytes = 4 * 1024 * 1024;
const int kStepsPerThread = 2500;
const int kStepsPerFrame = 60000;
const int kFrameBudgetMs = 6;
const int kSharedVariables = 1024;

struct CallFrame {
    Int32 locals[32];
    UInt8 *returnAddress;
    UInt16 stackDepth;
    UInt16 andOrState;
    Bool8 cmpFlag;
    Bool8 notForLatest;
};

struct Thread {
    bool used;
    bool active;
    bool stop;
    char name[40];
    std::string path;
    std::string folder;
    std::vector<UInt8> code;
    CRunningScript script;
    int callDepth;
    CallFrame calls[kMaxCalls];
    FILE *files[kMaxOpenFiles];
    UInt32 lastPed;
    UInt32 lastVehicle;
    UInt32 lastObject;
};

struct ScriptFile {
    std::string path;
    std::string folder;
    std::string name;
    bool mission;
};

Thread gThreads[kMaxThreads];
std::vector<ScriptFile> gScripts;
std::map<std::string, std::string> gByName;
bool gScanned;
bool gStarted;
CPlayerPed *gLastPlayer;
UInt32 gShared[kSharedVariables];
bool gWarnedAudio;
bool gWarnedKey;

void Log(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    fputs("[cleo] ", stderr);
    vfprintf(stderr, format, args);
    fputc('\n', stderr);
    va_end(args);
}

bool PathLess(const ScriptFile &a, const ScriptFile &b)
{
    return strcasecmp(a.path.c_str(), b.path.c_str()) < 0;
}

bool EndsWithNoCase(const std::string &text, const char *suffix)
{
    size_t n = strlen(suffix);
    return text.size() >= n && strcasecmp(text.c_str() + text.size() - n, suffix) == 0;
}

std::string Lower(const std::string &text)
{
    std::string out(text);
    for (size_t i = 0; i < out.size(); i++)
        if (out[i] >= 'A' && out[i] <= 'Z')
            out[i] = (char)(out[i] - 'A' + 'a');
    return out;
}

std::string BaseName(const std::string &path)
{
    size_t slash = path.find_last_of("/\\");
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

std::string FolderOf(const std::string &path)
{
    size_t slash = path.find_last_of("/\\");
    return slash == std::string::npos ? std::string(".") : path.substr(0, slash);
}

std::string WithoutExtension(const std::string &name)
{
    size_t dot = name.find_last_of('.');
    return dot == std::string::npos ? name : name.substr(0, dot);
}

bool ScriptExtension(const std::string &name)
{
    return EndsWithNoCase(name, ".cs") || EndsWithNoCase(name, ".cs3") || EndsWithNoCase(name, ".cs4") ||
           EndsWithNoCase(name, ".csa") || EndsWithNoCase(name, ".csi");
}

void AddScriptFile(const std::string &path)
{
    std::string name = BaseName(path);
    if (!ScriptExtension(name))
        return;
    std::string lower = Lower(path);
    for (size_t i = 0; i < gScripts.size(); i++)
        if (Lower(gScripts[i].path) == lower)
            return;

    ScriptFile file;
    file.path = path;
    file.folder = FolderOf(path);
    file.name = WithoutExtension(name);
    file.mission = EndsWithNoCase(name, ".cm");
    gScripts.push_back(file);

    std::string key = Lower(BaseName(path));
    if (gByName.find(key) == gByName.end())
        gByName[key] = path;
    std::string stem = Lower(file.name);
    if (gByName.find(stem) == gByName.end())
        gByName[stem] = path;
    if (gByName.find(stem + ".cs") == gByName.end())
        gByName[stem + ".cs"] = path;
    if (gByName.find(stem + ".cs3") == gByName.end())
        gByName[stem + ".cs3"] = path;
    if (gByName.find(stem + ".cs4") == gByName.end())
        gByName[stem + ".cs4"] = path;
}

void ScanFolder(const std::string &folder, int depth)
{
    if (depth > 8)
        return;
    DIR *dir = opendir(folder.c_str());
    if (!dir)
        return;

    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL)
    {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
            continue;
        std::string path = folder + "/" + entry->d_name;
        struct stat info;
        if (stat(path.c_str(), &info) != 0)
            continue;
        if (S_ISDIR(info.st_mode))
        {
            if (strcmp(entry->d_name, ".staging") == 0 || strcmp(entry->d_name, ".installed") == 0 ||
                strcmp(entry->d_name, "mods-removed") == 0)
                continue;
            ScanFolder(path, depth + 1);
        }
        else if (S_ISREG(info.st_mode))
        {
            AddScriptFile(path);
        }
    }
    closedir(dir);
}

void Scan()
{
    if (gScanned)
        return;
    gScanned = true;

    ScanFolder(ResolvePath("modloader"), 0);
    std::string cleo = ResolvePath("CLEO");
    ScanFolder(cleo, 0);
    if (strcasecmp(cleo.c_str(), ResolvePath("cleo").c_str()) != 0)
        ScanFolder(ResolvePath("cleo"), 0);

    std::sort(gScripts.begin(), gScripts.end(), PathLess);

    Log("found %d script%s", (int)gScripts.size(), gScripts.size() == 1 ? "" : "s");
    for (size_t i = 0; i < gScripts.size(); i++)
        Log("  %s", gScripts[i].path.c_str());
}

Thread *ThreadFor(CRunningScript *script)
{
    for (int i = 0; i < kMaxThreads; i++)
        if (gThreads[i].used && gThreads[i].active && &gThreads[i].script == script)
            return &gThreads[i];
    return NULL;
}

void CloseFiles(Thread *thread)
{
    for (int i = 0; i < kMaxOpenFiles; i++)
    {
        if (thread->files[i])
        {
            fclose(thread->files[i]);
            thread->files[i] = NULL;
        }
    }
}

bool ReadWholeFile(const std::string &path, std::vector<UInt8> &out)
{
    FILE *file = fopen(path.c_str(), "rb");
    if (!file)
        return false;
    if (fseek(file, 0, SEEK_END) != 0)
    {
        fclose(file);
        return false;
    }
    long size = ftell(file);
    if (size < 0 || size > kMaxFileBytes)
    {
        fclose(file);
        return false;
    }
    rewind(file);
    out.resize((size_t)size + 512);
    if (size > 0 && fread(&out[0], 1, (size_t)size, file) != (size_t)size)
    {
        fclose(file);
        return false;
    }
    for (int i = 0; i < 512; i++)
        out[(size_t)size + i] = 0;
    fclose(file);
    return true;
}

void StopThread(Thread *thread)
{
    thread->active = false;
    thread->stop = false;
    thread->code.clear();
    thread->callDepth = 0;
    CloseFiles(thread);
}

bool StartThread(const ScriptFile &file)
{
    int slot = -1;
    for (int i = 0; i < kMaxThreads; i++)
    {
        if (!gThreads[i].used)
        {
            slot = i;
            break;
        }
        if (!gThreads[i].active)
        {
            slot = i;
            break;
        }
    }
    if (slot < 0)
    {
        Log("%s: no free script thread (max %d)", file.name.c_str(), kMaxThreads);
        return false;
    }

    Thread &thread = gThreads[slot];
    if (thread.used)
        StopThread(&thread);

    if (!ReadWholeFile(file.path, thread.code))
    {
        Log("%s: cannot read the script", file.path.c_str());
        return false;
    }

    thread.used = true;
    thread.active = true;
    thread.stop = false;
    thread.path = file.path;
    thread.folder = file.folder;
    thread.callDepth = 0;
    thread.lastPed = 0;
    thread.lastVehicle = 0;
    thread.lastObject = 0;
    for (int i = 0; i < kMaxOpenFiles; i++)
        thread.files[i] = NULL;

    strncpy(thread.name, file.name.c_str(), sizeof(thread.name) - 1);
    thread.name[sizeof(thread.name) - 1] = 0;

    CRunningScript &script = thread.script;
    script.Init();
    script.BaseAddressOfThisScript = &thread.code[0];
    script.PCPointer = &thread.code[0];
    script.bActive = true;
    script.ActivateTime = 0;
    script.IsThisAMissionScript = false;
    script.ThisMustBeTheOnlyMissionRunning = false;
    strncpy(script.ScriptName, thread.name, SCRIPT_TEXT_LABEL_LENGTH - 1);
    script.ScriptName[SCRIPT_TEXT_LABEL_LENGTH - 1] = 0;
    return true;
}

void StartAll()
{
    Scan();
    int started = 0;
    for (size_t i = 0; i < gScripts.size(); i++)
    {
        if (EndsWithNoCase(gScripts[i].path, ".csi"))
            continue;
        if (StartThread(gScripts[i]))
            started++;
    }
    gStarted = true;
    Log("started %d script%s", started, started == 1 ? "" : "s");
}

void StopAll()
{
    for (int i = 0; i < kMaxThreads; i++)
        if (gThreads[i].used)
            StopThread(&gThreads[i]);
    gStarted = false;
}

// ---- script parameters -----------------------------------------------------

Int32 ParamInt(CRunningScript *script)
{
    script->CollectParameters(1);
    return ScriptParams[0];
}

float ParamFloat(CRunningScript *script)
{
    script->CollectParameters(1);
    return *(float *)&ScriptParams[0];
}

void SetResult(CRunningScript *script, Int32 value)
{
    ScriptParams[0] = value;
    script->StoreParameters(1);
}

void SetResultFloat(CRunningScript *script, float value)
{
    *(float *)&ScriptParams[0] = value;
    script->StoreParameters(1);
}

void SetCondition(CRunningScript *script, bool result)
{
    script->UpdateCompareFlag(result ? TRUE : FALSE);
}

// A jump offset in a custom script is relative to that script's own bytes, as
// GTA's negative label offsets are relative to the script's base. The game's
// UpdatePC would use ScriptSpace for positive values, which is main.scm's.
bool ScriptJump(Thread *thread, CRunningScript *script, Int32 offset)
{
    Int64 distance = offset < 0 ? -(Int64)offset : (Int64)offset;
    if (distance < 0 || (size_t)distance >= thread->code.size())
        return false;
    script->PCPointer = script->BaseAddressOfThisScript + (ptrdiff_t)distance;
    return true;
}

bool SafeScriptPath(const std::string &name, std::string &out)
{
    if (name.empty() || name[0] == '/' || name[0] == '\\')
        return false;
    if (name.find("..") != std::string::npos)
        return false;
    if (name.size() > 1 && name[1] == ':')
        return false;
    out = ResolvePath(name.c_str());
    return true;
}

bool ReadString(CRunningScript *script, char *out, int capacity)
{
    if (capacity <= 0)
        return false;
    out[0] = 0;
    UInt8 type = *script->PCPointer;
    UInt8 *pc = script->PCPointer;

    switch (type)
    {
    case ARGLIST_TEXT_LABEL:
        pc++;
        for (int i = 0; i < SCRIPT_TEXT_LABEL_LENGTH; i++)
            if (i < capacity - 1)
                out[i] = (char)pc[i];
        out[std::min(capacity - 1, SCRIPT_TEXT_LABEL_LENGTH)] = 0;
        pc += SCRIPT_TEXT_LABEL_LENGTH;
        break;
    case ARGLIST_TEXT_LABEL16:
        pc++;
        for (int i = 0; i < SCRIPT_TEXT_LABEL16_LENGTH; i++)
            if (i < capacity - 1)
                out[i] = (char)pc[i];
        out[std::min(capacity - 1, SCRIPT_TEXT_LABEL16_LENGTH)] = 0;
        pc += SCRIPT_TEXT_LABEL16_LENGTH;
        break;
    case ARGLIST_LONG_TEXT_LABEL:
    {
        pc++;
        int length = *pc++;
        int copy = length < capacity - 1 ? length : capacity - 1;
        memcpy(out, pc, (size_t)copy);
        out[copy] = 0;
        pc += length;
        break;
    }
    case ARGLIST_GLOBAL_TEXT_LABEL_VARIABLE:
    case ARGLIST_GLOBAL_TEXT_LABEL16_VARIABLE:
    {
        pc++;
        UInt16 index = (UInt16)(pc[0] | (pc[1] << 8));
        pc += 2;
        const char *source = (const char *)&CTheScripts::ScriptSpace[index];
        int limit = type == ARGLIST_GLOBAL_TEXT_LABEL_VARIABLE ? SCRIPT_TEXT_LABEL_LENGTH : SCRIPT_TEXT_LABEL16_LENGTH;
        int n = std::min(limit, capacity - 1);
        memcpy(out, source, (size_t)n);
        out[n] = 0;
        break;
    }
    case ARGLIST_LOCAL_TEXT_LABEL_VARIABLE:
    case ARGLIST_LOCAL_TEXT_LABEL16_VARIABLE:
    {
        pc++;
        UInt16 index = (UInt16)(pc[0] | (pc[1] << 8));
        pc += 2;
        const char *source = (const char *)script->GetPointerToLocalVariable(index);
        int limit = type == ARGLIST_LOCAL_TEXT_LABEL_VARIABLE ? SCRIPT_TEXT_LABEL_LENGTH : SCRIPT_TEXT_LABEL16_LENGTH;
        int n = std::min(limit, capacity - 1);
        memcpy(out, source, (size_t)n);
        out[n] = 0;
        break;
    }
    case ARGLIST_GLOBAL_TEXT_LABEL_ARRAY:
    case ARGLIST_GLOBAL_TEXT_LABEL16_ARRAY:
    case ARGLIST_LOCAL_TEXT_LABEL_ARRAY:
    case ARGLIST_LOCAL_TEXT_LABEL16_ARRAY:
    {
        bool global = type == ARGLIST_GLOBAL_TEXT_LABEL_ARRAY || type == ARGLIST_GLOBAL_TEXT_LABEL16_ARRAY;
        bool wide = type == ARGLIST_GLOBAL_TEXT_LABEL16_ARRAY || type == ARGLIST_LOCAL_TEXT_LABEL16_ARRAY;
        pc++;
        UInt16 base = (UInt16)(pc[0] | (pc[1] << 8));
        UInt16 varIndex = (UInt16)(pc[2] | (pc[3] << 8));
        UInt16 arrayInfo = (UInt16)(pc[4] | (pc[5] << 8));
        pc += 6;
        Int32 index;
        if (arrayInfo & ARRAY_INDEX_IS_GLOBAL)
            index = *(Int32 *)&CTheScripts::ScriptSpace[varIndex];
        else
            index = *script->GetPointerToLocalVariable(varIndex);
        const char *source;
        if (global)
            source = (const char *)&CTheScripts::ScriptSpace[base + (wide ? 16 : 8) * index];
        else
            source = (const char *)script->GetPointerToLocalArrayElement(base, (UInt16)index, wide ? 4 : 2);
        int limit = wide ? SCRIPT_TEXT_LABEL16_LENGTH : SCRIPT_TEXT_LABEL_LENGTH;
        int n = std::min(limit, capacity - 1);
        memcpy(out, source, (size_t)n);
        out[n] = 0;
        break;
    }
    default:
        return false;
    }

    script->PCPointer = pc;
    return true;
}

bool ReadStringOrMode(CRunningScript *script, char *out, int capacity)
{
    UInt8 type = *script->PCPointer;
    if (type >= ARGLIST_VALUE && type <= ARGLIST_LOCAL_ARRAY)
    {
        script->CollectParameters(1);
        out[0] = (char)(ScriptParams[0] & 0xff);
        out[1] = (char)((ScriptParams[0] >> 8) & 0xff);
        out[2] = (char)((ScriptParams[0] >> 16) & 0xff);
        out[3] = (char)((ScriptParams[0] >> 24) & 0xff);
        out[4] = 0;
        return true;
    }
    return ReadString(script, out, capacity);
}

// Skips the rest of a command's operand list, including its 0 terminator. Text
// operands have to go through ReadString: CollectParameters has no case for
// them and would not advance, looping forever.
void SkipParametersToEnd(CRunningScript *script)
{
    while (*script->PCPointer)
    {
        UInt8 type = *script->PCPointer;
        if (type >= ARGLIST_TEXT_LABEL && type <= ARGLIST_LOCAL_TEXT_LABEL16_ARRAY)
        {
            char ignored[64];
            if (!ReadString(script, ignored, sizeof(ignored)))
                script->PCPointer++;
        }
        else if (type >= ARGLIST_VALUE && type <= ARGLIST_LOCAL_ARRAY)
        {
            script->CollectParameters(1);
        }
        else
        {
            script->PCPointer++;
        }
    }
    script->PCPointer++;
}

// Passes the operand list after 0A92/0A94's file name to the new script's
// locals, like CLEO does. Text arguments are accepted but arrive empty; the
// caller's list always ends in a 0, which this consumes.
void PassArguments(CRunningScript *from, CRunningScript *to)
{
    int slot = 0;
    while (*from->PCPointer)
    {
        UInt8 type = *from->PCPointer;
        if (type >= ARGLIST_TEXT_LABEL && type <= ARGLIST_LOCAL_TEXT_LABEL16_ARRAY)
        {
            char ignored[64];
            if (!ReadString(from, ignored, sizeof(ignored)))
                from->PCPointer++;
        }
        else if (type >= ARGLIST_VALUE && type <= ARGLIST_LOCAL_ARRAY)
        {
            from->CollectParameters(1);
            if (slot < NUM_LOCAL_VARIABLES)
                to->Locals[slot] = ScriptParams[0];
        }
        else
        {
            from->PCPointer++;
        }
        slot++;
    }
    from->PCPointer++;
}

// The % formatter CLEO scripts use. It reads its arguments from the script in
// the order of the conversions, as CLEO does.
void FormatString(CRunningScript *script, char *out, int capacity, const char *format)
{
    int written = 0;
    while (*format && written < capacity - 1)
    {
        if (*format != '%')
        {
            out[written++] = *format++;
            continue;
        }
        const char *start = format++;
        if (*format == '%')
        {
            out[written++] = '%';
            format++;
            continue;
        }
        char spec[32];
        int specLength = 1;
        spec[0] = '%';
        while (*format && strchr("-+ #0", *format) && specLength < 30)
            spec[specLength++] = *format++;
        while (*format && ((*format >= '0' && *format <= '9') || *format == '.') && specLength < 30)
            spec[specLength++] = *format++;
        char conversion = *format ? *format++ : 0;
        spec[specLength++] = conversion;
        spec[specLength] = 0;
        (void)start;

        char temp[512];
        temp[0] = 0;
        switch (conversion)
        {
        case 'd':
        case 'i':
        case 'u':
        case 'x':
        case 'X':
        case 'o':
            snprintf(temp, sizeof(temp), spec, ParamInt(script));
            break;
        case 'f':
        case 'g':
        case 'e':
        case 'E':
            snprintf(temp, sizeof(temp), spec, (double)ParamFloat(script));
            break;
        case 'c':
            snprintf(temp, sizeof(temp), spec, ParamInt(script));
            break;
        case 's':
        {
            char text[512];
            if (ReadString(script, text, sizeof(text)))
            {
                spec[specLength - 1] = 's';
                snprintf(temp, sizeof(temp), spec, text);
            }
            break;
        }
        default:
            temp[0] = 0;
            break;
        }
        for (int i = 0; temp[i] && written < capacity - 1; i++)
            out[written++] = temp[i];
    }
    out[written] = 0;
}

std::string FindScriptFile(Thread *thread, const char *name)
{
    std::string wanted = Lower(BaseName(name));
    if (gByName.find(wanted) != gByName.end())
        return gByName[wanted];

    std::string candidate = thread->folder + "/" + name;
    if (access(candidate.c_str(), R_OK) == 0)
        return candidate;
    candidate = ResolvePath(name);
    if (access(candidate.c_str(), R_OK) == 0)
        return candidate;
    return std::string();
}

// ---- CLEO commands ---------------------------------------------------------

bool StartNamedScript(Thread *from, CRunningScript *script, const char *name, bool mission, bool *condition)
{
    std::string path = FindScriptFile(from, name);
    if (path.empty() && mission)
        path = FindScriptFile(from, (std::string(name) + ".cm").c_str());
    if (path.empty())
    {
        *condition = false;
        Log("%s: 0A92 cannot find %s", from->name, name);
        SkipParametersToEnd(script);
        return false;
    }

    ScriptFile file;
    file.path = path;
    file.folder = FolderOf(path);
    file.name = WithoutExtension(BaseName(path));
    file.mission = mission;

    int slot = -1;
    for (int i = 0; i < kMaxThreads; i++)
        if (!gThreads[i].used || !gThreads[i].active)
        {
            slot = i;
            break;
        }
    if (slot < 0)
    {
        *condition = false;
        Log("%s: 0A92 no free thread for %s", from->name, name);
        SkipParametersToEnd(script);
        return false;
    }

    Thread &target = gThreads[slot];
    if (target.used)
        StopThread(&target);
    if (!ReadWholeFile(file.path, target.code))
    {
        *condition = false;
        Log("%s: cannot read %s", from->name, file.path.c_str());
        SkipParametersToEnd(script);
        return false;
    }

    target.used = true;
    target.active = true;
    target.stop = false;
    target.path = file.path;
    target.folder = file.folder;
    target.callDepth = 0;
    target.lastPed = target.lastVehicle = target.lastObject = 0;
    for (int i = 0; i < kMaxOpenFiles; i++)
        target.files[i] = NULL;

    strncpy(target.name, file.name.c_str(), sizeof(target.name) - 1);
    target.name[sizeof(target.name) - 1] = 0;

    target.script.Init();
    target.script.BaseAddressOfThisScript = &target.code[0];
    target.script.PCPointer = &target.code[0];
    target.script.bActive = true;
    target.script.IsThisAMissionScript = false;
    target.script.ThisMustBeTheOnlyMissionRunning = false;
    strncpy(target.script.ScriptName, target.name, SCRIPT_TEXT_LABEL_LENGTH - 1);

    PassArguments(script, &target.script);
    *condition = true;
    Log("%s: started %s", from->name, file.name.c_str());
    return true;
}

FILE *OpenFileBySlot(Thread *thread, Int32 handle)
{
    if (handle < 1 || handle > kMaxOpenFiles)
        return NULL;
    return thread->files[handle - 1];
}

Int32 StoreOpenFile(Thread *thread, FILE *file)
{
    for (int i = 0; i < kMaxOpenFiles; i++)
    {
        if (!thread->files[i])
        {
            thread->files[i] = file;
            return i + 1;
        }
    }
    return 0;
}

bool HandleOpcode(Thread *thread, CRunningScript *script, Int32 opcode)
{
    switch (opcode)
    {
    case COMMAND_GOTO:
    {
        Int32 offset = ParamInt(script);
        if (!ScriptJump(thread, script, offset))
        {
            Log("%s: jump outside the script", thread->name);
            return false;
        }
        return true;
    }
    case COMMAND_GOTO_IF_FALSE:
    case COMMAND_GOTO_IF_TRUE:
    {
        Int32 offset = ParamInt(script);
        bool take = opcode == COMMAND_GOTO_IF_TRUE ? (script->CmpFlag != 0) : (script->CmpFlag == 0);
        if (take && !ScriptJump(thread, script, offset))
        {
            Log("%s: conditional jump outside the script", thread->name);
            return false;
        }
        return true;
    }
    case COMMAND_GOSUB:
    {
        Int32 offset = ParamInt(script);
        if (script->StackDepth >= MAX_STACK_DEPTH)
        {
            Log("%s: gosub stack overflow", thread->name);
            return false;
        }
        UInt8 *returnAddress = script->PCPointer;
        if (!ScriptJump(thread, script, offset))
        {
            Log("%s: gosub outside the script", thread->name);
            return false;
        }
        script->PCStack[script->StackDepth++] = returnAddress;
        return true;
    }
    case COMMAND_RETURN:
        if (script->StackDepth == 0)
        {
            Log("%s: return without a gosub", thread->name);
            return false;
        }
        script->PCPointer = script->PCStack[--script->StackDepth];
        return true;

    case 0x0A8C:  // write memory: PC address, refused
    case 0x0A8D:  // read memory: PC address, refused
        Log("%s: opcode %04X (PC memory) is not supported; script stopped", thread->name, (unsigned)opcode);
        return false;

    case 0x0A8E:
        script->CollectParameters(2);
        ScriptParams[0] = ScriptParams[0] + ScriptParams[1];
        script->StoreParameters(1);
        return true;
    case 0x0A8F:
        script->CollectParameters(2);
        ScriptParams[0] = ScriptParams[0] - ScriptParams[1];
        script->StoreParameters(1);
        return true;
    case 0x0A90:
        script->CollectParameters(2);
        ScriptParams[0] = ScriptParams[0] * ScriptParams[1];
        script->StoreParameters(1);
        return true;
    case 0x0A91:
        script->CollectParameters(2);
        ScriptParams[0] = ScriptParams[1] ? ScriptParams[0] / ScriptParams[1] : 0;
        script->StoreParameters(1);
        return true;

    case 0x0A92:
    {
        char name[260];
        if (!ReadString(script, name, sizeof(name)))
            return false;
        bool condition = false;
        StartNamedScript(thread, script, name, false, &condition);
        SetCondition(script, condition);
        return true;
    }
    case 0x0A93:
    case 0x004E:
        Log("%s: script ended", thread->name);
        return false;
    case 0x0A94:
    {
        char name[260];
        if (*script->PCPointer >= ARGLIST_VALUE && *script->PCPointer <= ARGLIST_LOCAL_ARRAY)
        {
            Int32 number = ParamInt(script);
            snprintf(name, sizeof(name), "%d", (int)number);
        }
        else if (!ReadString(script, name, sizeof(name)))
            return false;
        bool condition = false;
        StartNamedScript(thread, script, name, true, &condition);
        SetCondition(script, condition);
        return true;
    }
    case 0x0A95:
        return true;  // thread saving: scripts are not part of the save
    case 0x0A96:
    case 0x0A97:
    case 0x0A98:
        // a PC struct pointer; no script can use it here
        ParamInt(script);
        SetResult(script, 0);
        return true;
    case 0x0A99:
        if (*script->PCPointer >= ARGLIST_VALUE && *script->PCPointer <= ARGLIST_LOCAL_ARRAY)
            ParamInt(script);
        else
        {
            char ignored[260];
            ReadString(script, ignored, sizeof(ignored));
        }
        return true;

    case 0x0A9A:  // open file
    {
        char name[260], mode[16];
        if (!ReadString(script, name, sizeof(name)))
            return false;
        if (!ReadStringOrMode(script, mode, sizeof(mode)))
            return false;
        std::string path;
        FILE *file = NULL;
        if (SafeScriptPath(name, path))
            file = fopen(path.c_str(), mode);
        Int32 handle = file ? StoreOpenFile(thread, file) : 0;
        if (file && !handle)
            fclose(file);
        SetResult(script, handle);
        SetCondition(script, handle != 0);
        return true;
    }
    case 0x0A9B:  // close file
    {
        Int32 handle = ParamInt(script);
        FILE *file = OpenFileBySlot(thread, handle);
        if (file)
        {
            fclose(file);
            thread->files[handle - 1] = NULL;
        }
        return true;
    }
    case 0x0A9C:  // file size
    {
        Int32 handle = ParamInt(script);
        FILE *file = OpenFileBySlot(thread, handle);
        long size = 0;
        if (file)
        {
            long here = ftell(file);
            fseek(file, 0, SEEK_END);
            size = ftell(file);
            fseek(file, here, SEEK_SET);
        }
        SetResult(script, (Int32)size);
        return true;
    }
    case 0x0A9D:  // read file
    {
        Int32 handle = ParamInt(script);
        Int32 size = ParamInt(script);
        Int32 *destination = script->GetPointerToScriptVariable(SCOPE_LOCAL);
        FILE *file = OpenFileBySlot(thread, handle);
        if (size > kMaxFileBytes)
            size = kMaxFileBytes;
        if (file && destination && size > 0)
            fread(destination, 1, (size_t)size, file);
        return true;
    }
    case 0x0A9E:  // write file
    {
        Int32 handle = ParamInt(script);
        Int32 size = ParamInt(script);
        Int32 *source = script->GetPointerToScriptVariable(SCOPE_LOCAL);
        FILE *file = OpenFileBySlot(thread, handle);
        if (size > kMaxFileBytes)
            size = kMaxFileBytes;
        if (file && source && size > 0)
        {
            fwrite(source, 1, (size_t)size, file);
            fflush(file);
        }
        return true;
    }
    case 0x0A9F:
        Log("%s: opcode 0A9F (script pointer) is not supported; script stopped", thread->name);
        return false;

    case 0x0AA0:  // gosub if false
    {
        Int32 offset = ParamInt(script);
        if (!script->CmpFlag)
        {
            if (script->StackDepth >= MAX_STACK_DEPTH)
            {
                Log("%s: 0AA0 gosub stack overflow", thread->name);
                return false;
            }
            script->PCStack[script->StackDepth++] = script->PCPointer;
            if (!ScriptJump(thread, script, offset))
            {
                Log("%s: 0AA0 jump outside the script", thread->name);
                return false;
            }
        }
        return true;
    }
    case 0x0AA1:  // return if false
        if (!script->CmpFlag && script->StackDepth > 0)
            script->PCPointer = script->PCStack[--script->StackDepth];
        return true;
    case 0x0AA2:
    case 0x0AA3:
    case 0x0AA4:
    case 0x0AA5:
    case 0x0AA6:
    case 0x0AA7:
    case 0x0AA8:
        Log("%s: opcode %04X (native PC code) is not supported; script stopped", thread->name, (unsigned)opcode);
        return false;
    case 0x0AA9:
        SetCondition(script, true);
        return true;
    case 0x0AAA:
    {
        char ignored[260];
        ReadString(script, ignored, sizeof(ignored));
        SetResult(script, 0);
        SetCondition(script, false);
        return true;
    }

    case 0x0AAB:  // file exists
    {
        char name[260];
        std::string path;
        bool exists = ReadString(script, name, sizeof(name)) && SafeScriptPath(name, path) &&
                      access(path.c_str(), R_OK) == 0;
        SetCondition(script, exists);
        return true;
    }
    case 0x0AAC:
    case 0x0AB9:
    case 0x0ABB:
    case 0x0AC1:
    case 0x0AAF:
        if (!gWarnedAudio)
        {
            Log("%s: audio streams are not implemented", thread->name);
            gWarnedAudio = true;
        }
        if (opcode == 0x0AAC || opcode == 0x0AC1)
        {
            char ignored[260];
            ReadString(script, ignored, sizeof(ignored));
        }
        else
        {
            ParamInt(script);
        }
        SetResult(script, 0);
        if (opcode == 0x0AAC || opcode == 0x0AC1)
            SetCondition(script, false);
        return true;
    case 0x0ABD:  // vehicle siren on
    case 0x0ABE:  // vehicle engine on
        ParamInt(script);
        SetCondition(script, false);
        return true;
    case 0x0ABF:  // set vehicle engine state
        ParamInt(script);
        ParamInt(script);
        return true;
    case 0x0AAD:
    case 0x0AAE:
    case 0x0ABC:
    case 0x0AC0:
    case 0x0AC2:
    case 0x0AC3:
    case 0x0AC4:
    case 0x0AC5:
        ParamInt(script);
        if (opcode == 0x0AAD)
            ParamInt(script);
        else if (opcode == 0x0ABC)
            ParamFloat(script);
        else if (opcode == 0x0AC2)
        {
            ParamFloat(script);
            ParamFloat(script);
            ParamFloat(script);
        }
        else if (opcode == 0x0AC0 || opcode == 0x0AC3 || opcode == 0x0AC4 || opcode == 0x0AC5)
            ParamInt(script);
        return true;

    case 0x0AB0:  // key pressed
        if (!gWarnedKey)
        {
            Log("%s: keyboard checks return false on touch screens", thread->name);
            gWarnedKey = true;
        }
        ParamInt(script);
        SetCondition(script, false);
        return true;

    case 0x0AB1:  // CLEO call
    {
        Int32 label = ParamInt(script);
        Int32 count = ParamInt(script);
        if (thread->callDepth >= kMaxCalls)
        {
            Log("%s: 0AB1 calls nested too deep", thread->name);
            return false;
        }
        CallFrame &frame = thread->calls[thread->callDepth++];
        memcpy(frame.locals, script->Locals, 32 * sizeof(Int32));
        frame.stackDepth = script->StackDepth;
        frame.andOrState = script->AndOrState;
        frame.cmpFlag = script->CmpFlag;
        frame.notForLatest = script->NotForLatestExpression;
        int keep = count > 32 ? 32 : count;
        for (int i = 0; i < keep; i++)
        {
            if (*script->PCPointer > ARGLIST_LOCAL_ARRAY)
            {
                Log("%s: 0AB1 text arguments are not supported", thread->name);
                return false;
            }
            script->CollectParameters(1);
            script->Locals[i] = ScriptParams[0];
        }
        if (count > 32)
            for (Int32 i = 32; i < count; i++)
                script->CollectParameters(1);
        frame.returnAddress = script->PCPointer;
        for (int i = keep; i < 32; i++)
            script->Locals[i] = 0;
        if (!ScriptJump(thread, script, label))
        {
            Log("%s: 0AB1 call outside the script", thread->name);
            return false;
        }
        return true;
    }
    case 0x0AB2:  // CLEO return
    {
        Int32 count = ParamInt(script);
        if (thread->callDepth <= 0)
        {
            Log("%s: 0AB2 without a call", thread->name);
            return false;
        }
        if (count > 32)
            count = 32;
        for (int i = 0; i < count; i++)
            script->CollectParameters(1);
        CallFrame &frame = thread->calls[--thread->callDepth];
        memcpy(script->Locals, frame.locals, 32 * sizeof(Int32));
        script->PCPointer = frame.returnAddress;
        script->StackDepth = frame.stackDepth;
        script->AndOrState = frame.andOrState;
        script->CmpFlag = frame.cmpFlag;
        script->NotForLatestExpression = frame.notForLatest;
        script->StoreParameters((Int16)count);
        // the call site's return variables are a terminated operand list: after
        // writing the ones the caller has room for, skip the rest and the 0
        SkipParametersToEnd(script);
        return true;
    }
    case 0x0AB3:
    {
        Int32 index = ParamInt(script);
        Int32 value = ParamInt(script);
        if (index >= 0 && index < kSharedVariables)
            gShared[index] = (UInt32)value;
        return true;
    }
    case 0x0AB4:
    {
        Int32 index = ParamInt(script);
        SetResult(script, index >= 0 && index < kSharedVariables ? (Int32)gShared[index] : 0);
        return true;
    }
    case 0x0AB5:
    case 0x0AB6:
    case 0x0ADD:
        Log("%s: opcode %04X is not supported; script stopped", thread->name, (unsigned)opcode);
        return false;
    case 0x0AB7:
    {
        Int32 handle = ParamInt(script);
        CVehicle *vehicle = CPools::GetVehiclePool().GetAt(handle);
        SetResult(script, vehicle && vehicle->pHandling ? vehicle->pHandling->Transmission.m_nNumberOfGears : 0);
        return true;
    }
    case 0x0AB8:
    {
        Int32 handle = ParamInt(script);
        CVehicle *vehicle = CPools::GetVehiclePool().GetAt(handle);
        SetResult(script, vehicle ? vehicle->m_nCurrentGear : 0);
        return true;
    }
    case 0x0ABA:  // end scripts by name
    {
        char name[260];
        if (!ReadString(script, name, sizeof(name)))
            return false;
        for (int i = 0; i < kMaxThreads; i++)
            if (gThreads[i].used && gThreads[i].active && strcasecmp(gThreads[i].name, name) == 0)
            {
                if (&gThreads[i] == thread)
                    return false;
                StopThread(&gThreads[i]);
            }
        return true;
    }

    case 0x0AC6:
    case 0x0AC7:
    case 0x0AC8:
    case 0x0AC9:
        Log("%s: opcode %04X (script memory pointer) is not supported; script stopped", thread->name,
            (unsigned)opcode);
        return false;

    case 0x0ACA:
    {
        char text[512];
        if (ReadString(script, text, sizeof(text)))
            CHud::SetHelpMessage(text, false, false, false);
        return true;
    }
    case 0x0ACB:
    {
        char text[512];
        if (!ReadString(script, text, sizeof(text)))
            return false;
        UInt32 time = (UInt32)ParamInt(script);
        UInt16 style = (UInt16)ParamInt(script);
        CMessages::AddBigMessage(text, time, style > 0 ? style - 1 : 0);
        return true;
    }
    case 0x0ACC:
    {
        char text[512];
        if (!ReadString(script, text, sizeof(text)))
            return false;
        UInt32 time = (UInt32)ParamInt(script);
        CMessages::AddMessage(text, time, 0, false);
        return true;
    }
    case 0x0ACD:
    {
        char text[512];
        if (!ReadString(script, text, sizeof(text)))
            return false;
        UInt32 time = (UInt32)ParamInt(script);
        CMessages::AddMessageJumpQ(text, time, 0, false);
        return true;
    }
    case 0x0ACE:
    case 0x0ACF:
    case 0x0AD0:
    case 0x0AD1:
    {
        char format[512], text[512];
        if (!ReadString(script, format, sizeof(format)))
            return false;
        UInt32 time = 0;
        UInt16 style = 0;
        if (opcode == 0x0ACF || opcode == 0x0AD0 || opcode == 0x0AD1)
            time = (UInt32)ParamInt(script);
        if (opcode == 0x0ACF)
            style = (UInt16)ParamInt(script);
        FormatString(script, text, sizeof(text), format);
        if (opcode == 0x0ACE)
            CHud::SetHelpMessage(text, false, false, false);
        else if (opcode == 0x0ACF)
            CMessages::AddBigMessage(text, time, style > 0 ? style - 1 : 0);
        else if (opcode == 0x0AD0)
            CMessages::AddMessage(text, time, 0, false);
        else
            CMessages::AddMessageJumpQ(text, time, 0, false);
        SkipParametersToEnd(script);
        return true;
    }
    case 0x0AD2:
        Log("%s: opcode 0AD2 (targeted actor) is not supported; script stopped", thread->name);
        return false;
    case 0x0AD3:
    {
        char format[512];
        Int32 *destination = script->GetPointerToScriptVariable(SCOPE_LOCAL);
        if (!destination || !ReadString(script, format, sizeof(format)))
            return false;
        FormatString(script, (char *)destination, SCRIPT_TEXT_LABEL16_LENGTH, format);
        SkipParametersToEnd(script);
        return true;
    }
    case 0x0AD4:
        Log("%s: opcode 0AD4 (scan string) is not supported; script stopped", thread->name);
        return false;
    case 0x0AD5:
    {
        Int32 handle = ParamInt(script);
        Int32 offset = ParamInt(script);
        Int32 origin = ParamInt(script);
        FILE *file = OpenFileBySlot(thread, handle);
        SetCondition(script, file && fseek(file, offset, origin) == 0);
        return true;
    }
    case 0x0AD6:
    {
        Int32 handle = ParamInt(script);
        FILE *file = OpenFileBySlot(thread, handle);
        SetCondition(script, file ? (feof(file) != 0) : true);
        return true;
    }
    case 0x0AD7:
    {
        Int32 handle = ParamInt(script);
        Int32 *buffer = script->GetPointerToScriptVariable(SCOPE_LOCAL);
        Int32 size = ParamInt(script);
        FILE *file = OpenFileBySlot(thread, handle);
        if (size > kMaxFileBytes)
            size = kMaxFileBytes;
        SetCondition(script, file && buffer && size > 1 && fgets((char *)buffer, (int)size, file) != NULL);
        return true;
    }
    case 0x0AD8:
    {
        Int32 handle = ParamInt(script);
        char text[512];
        FILE *file = OpenFileBySlot(thread, handle);
        bool ok = file && ReadString(script, text, sizeof(text)) && fputs(text, file) >= 0;
        if (file)
            fflush(file);
        SetCondition(script, ok);
        return true;
    }
    case 0x0AD9:
    {
        Int32 handle = ParamInt(script);
        char format[512], text[512];
        if (!ReadString(script, format, sizeof(format)))
            return false;
        FormatString(script, text, sizeof(text), format);
        FILE *file = OpenFileBySlot(thread, handle);
        if (file)
        {
            fputs(text, file);
            fflush(file);
        }
        SkipParametersToEnd(script);
        return true;
    }
    case 0x0ADA:
        Log("%s: opcode 0ADA (scan file) is not supported; script stopped", thread->name);
        return false;
    case 0x0ADB:
    {
        Int32 model = ParamInt(script);
        Int32 *destination = script->GetPointerToScriptVariable(SCOPE_LOCAL);
        CBaseModelInfo *info = model >= 0 && model < NUM_MODEL_INFOS ? CModelInfo::GetModelInfo(model) : NULL;
        CVehicleModelInfo *vehicle = info && info->GetModelType() == MI_TYPE_VEHICLE ? (CVehicleModelInfo *)info : NULL;
        if (destination)
        {
            memset(destination, 0, SCRIPT_TEXT_LABEL16_LENGTH);
            if (vehicle && vehicle->GetGameName())
                strncpy((char *)destination, vehicle->GetGameName(), SCRIPT_TEXT_LABEL16_LENGTH - 1);
        }
        return true;
    }
    case 0x0ADC:
    {
        char cheat[260];
        ReadString(script, cheat, sizeof(cheat));
        SetCondition(script, false);
        return true;
    }
    case 0x0ADE:
    {
        char label[16];
        Int32 *destination = script->GetPointerToScriptVariable(SCOPE_LOCAL);
        if (destination && ReadString(script, label, sizeof(label)))
        {
            memset(destination, 0, SCRIPT_TEXT_LABEL16_LENGTH);
            char *text = TheText.Get(label);
            if (text)
                strncpy((char *)destination, text, SCRIPT_TEXT_LABEL16_LENGTH - 1);
        }
        return true;
    }
    case 0x0ADF:
    case 0x0AE0:
        Log("%s: dynamic GXT entries are not supported; script stopped", thread->name);
        return false;
    case 0x0AE1:
    case 0x0AE2:
    case 0x0AE3:
    {
        float x = ParamFloat(script);
        float y = ParamFloat(script);
        float z = ParamFloat(script);
        float radius = ParamFloat(script);
        Int32 next = ParamInt(script);
        Int32 filter = opcode == 0x0AE1 ? ParamInt(script) : 0;
        (void)filter;
        UInt32 *last = opcode == 0x0AE1 ? &thread->lastPed : opcode == 0x0AE2 ? &thread->lastVehicle : &thread->lastObject;
        if (!next)
            *last = 0;
        bool found = false;
        Int32 handle = -1;
        int size = opcode == 0x0AE1   ? CPools::GetPedPool().GetSize()
                   : opcode == 0x0AE2 ? CPools::GetVehiclePool().GetSize()
                                      : CPools::GetObjectPool().GetSize();
        for (int i = (int)*last; i < size; i++)
        {
            CEntity *entity = NULL;
            if (opcode == 0x0AE1)
            {
                CPed *ped = CPools::GetPedPool().GetSlot(i);
                if (ped && !ped->IsPlayer() && ped->GetHealth() > 0.0f)
                    entity = ped;
            }
            else if (opcode == 0x0AE2)
            {
                CVehicle *vehicle = CPools::GetVehiclePool().GetSlot(i);
                if (vehicle && vehicle->m_nHealth > 0.0f)
                    entity = vehicle;
            }
            else
            {
                entity = CPools::GetObjectPool().GetSlot(i);
            }
            if (!entity)
                continue;
            CVector position = entity->GetPosition();
            float dx = position.x - x, dy = position.y - y, dz = position.z - z;
            if (radius >= 1000.0f || dx * dx + dy * dy + dz * dz <= radius * radius)
            {
                *last = (UInt32)(i + 1);
                if (opcode == 0x0AE1)
                    handle = CPools::GetPedRef((CPed *)entity);
                else if (opcode == 0x0AE2)
                    handle = CPools::GetVehicleRef((CVehicle *)entity);
                else
                    handle = CPools::GetObjectRef((CObject *)entity);
                found = true;
                break;
            }
        }
        if (!found)
            *last = 0;
        SetResult(script, handle);
        SetCondition(script, found);
        return true;
    }
    case 0x0AE9:
        Log("%s: opcode 0AE9 (pop float) is not supported; script stopped", thread->name);
        return false;
    case 0x0AEA:
    case 0x0AEB:
    case 0x0AEC:
        // a PC struct pointer -> handle; the pointer side is refused, so no handle
        ParamInt(script);
        SetResult(script, 0);
        return true;
    case 0x0AEE:
    {
        float base = ParamFloat(script);
        float power = ParamFloat(script);
        SetResultFloat(script, (float)pow(base, power));
        return true;
    }
    case 0x0AEF:
    {
        float value = ParamFloat(script);
        float base = ParamFloat(script);
        SetResultFloat(script, base > 0.0f && value > 0.0f ? (float)(log(value) / log(base)) : 0.0f);
        return true;
    }
    case 0x0B10:
    case 0x0B11:
    case 0x0B12:
    case 0x0B13:
    case 0x0B14:
    case 0x0B15:
    case 0x0B16:
    {
        Int32 a = ParamInt(script);
        Int32 b = opcode == 0x0B13 ? 0 : ParamInt(script);
        Int32 result = 0;
        switch (opcode)
        {
        case 0x0B10: result = a & b; break;
        case 0x0B11: result = a | b; break;
        case 0x0B12: result = a ^ b; break;
        case 0x0B13: result = ~a; break;
        case 0x0B14: result = b ? a % b : 0; break;
        case 0x0B15: result = (b < 0 || b >= 32) ? 0 : (Int32)((UInt32)a >> b); break;
        case 0x0B16: result = (b < 0 || b >= 32) ? 0 : (Int32)((UInt32)a << b); break;
        }
        SetResult(script, result);
        return true;
    }
    case 0x0B17:
    case 0x0B18:
    case 0x0B19:
    case 0x0B1A:
    case 0x0B1B:
    case 0x0B1C:
    case 0x0B1D:
    {
        Int32 *variable = script->GetPointerToScriptVariable(SCOPE_LOCAL);
        Int32 value = opcode == 0x0B1A ? 0 : ParamInt(script);
        if (variable)
        {
            switch (opcode)
            {
            case 0x0B17: *variable &= value; break;
            case 0x0B18: *variable |= value; break;
            case 0x0B19: *variable ^= value; break;
            case 0x0B1A: *variable = ~*variable; break;
            case 0x0B1B: *variable = value ? *variable % value : 0; break;
            case 0x0B1C: *variable = (value < 0 || value >= 32) ? 0 : (Int32)((UInt32)*variable >> value); break;
            case 0x0B1D: *variable = (value < 0 || value >= 32) ? 0 : (Int32)((UInt32)*variable << value); break;
            }
        }
        return true;
    }
    case 0x0DD5:  // platform: 0 = PC, which is what the supplied data is
    case 0x0DD6:
    case 0x0DD7:
        SetResult(script, 0);
        return true;
    case 0x0DD8:
    case 0x0DD9:
    case 0x0DDE:
        Log("%s: opcode %04X (native memory) is not supported; script stopped", thread->name, (unsigned)opcode);
        return false;
    case 0x0DDC:
    {
        Int32 index = ParamInt(script);
        Int32 value = ParamInt(script);
        if (index >= 0 && index < kSharedVariables)
            gShared[index] = (UInt32)value;
        return true;
    }
    case 0x0DDD:
    {
        Int32 index = ParamInt(script);
        SetResult(script, index >= 0 && index < kSharedVariables ? (Int32)gShared[index] : 0);
        return true;
    }
    default:
        Log("%s: opcode %04X is not implemented; script stopped", thread->name, (unsigned)opcode);
        return false;
    }
}

}  // namespace

extern "C" int PortCleoIsScript(CRunningScript *script)
{
    return ThreadFor(script) != NULL ? 1 : 0;
}

extern "C" signed char PortCleoProcessOpcode(CRunningScript *script, int command)
{
    Thread *thread = ThreadFor(script);
    if (!thread)
        return 1;

    // These start code out of main.scm's ScriptSpace, at an offset a custom
    // script cannot know. CLEO's own 0A92/0A94 are the supported way to start
    // another script.
    if (command == COMMAND_START_NEW_SCRIPT || command == COMMAND_LAUNCH_MISSION)
    {
        Log("%s: starting a main.scm script (command %04X) is not supported; script stopped", thread->name,
            (unsigned)command);
        thread->stop = true;
        return 1;
    }

    if (HandleOpcode(thread, script, command))
        return 0;
    thread->stop = true;
    return 1;
}

extern "C" void PortCleoInitialise()
{
    Scan();
}

extern "C" void PortCleoTick()
{
    CPlayerPed *player = FindPlayerPed(0);
    if (!player)
        return;

    if (!gStarted || (gLastPlayer && player != gLastPlayer))
    {
        if (gStarted)
            StopAll();
        gLastPlayer = player;
        StartAll();
    }
    gLastPlayer = player;

    clock_t started = clock();
    int totalSteps = 0;
    for (int i = 0; i < kMaxThreads; i++)
    {
        Thread &thread = gThreads[i];
        if (!thread.used || !thread.active)
            continue;
        if (CTimer::GetTimeInMilliseconds() < thread.script.ActivateTime)
            continue;

        int steps = 0;
        UInt8 *codeBegin = thread.code.empty() ? NULL : &thread.code[0];
        UInt8 *codeEnd = codeBegin ? codeBegin + thread.code.size() : NULL;
        while (steps < kStepsPerThread && totalSteps < kStepsPerFrame)
        {
            if ((clock() - started) * 1000 / CLOCKS_PER_SEC > kFrameBudgetMs)
                break;
            if (thread.stop)
                break;
            if (thread.script.PCPointer < codeBegin || thread.script.PCPointer >= codeEnd)
            {
                Log("%s: run past the end of the script", thread.name);
                thread.stop = true;
                break;
            }
            Int8 result = thread.script.ProcessOneCommand();
            steps++;
            totalSteps++;
            if (result || !thread.script.bActive)
                break;
            if (CTimer::GetTimeInMilliseconds() < thread.script.ActivateTime)
                break;
        }

        if (thread.stop || !thread.script.bActive)
        {
            if (thread.stop)
                Log("%s: stopped by a command", thread.name);
            StopThread(&thread);
        }
        else if (steps >= kStepsPerThread)
        {
            thread.script.ActivateTime = CTimer::GetTimeInMilliseconds() + 1;
        }
    }
}
