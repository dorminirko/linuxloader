// rawcontrols.ini for the g7 games (see rawControls64.h): each line says
// "the key the game asks for = the keys that answer it".
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ll64.h"
#include "rawControls64.h"
#include "../config/iniParser.h"

#define MAX_BINDS 64
#define MAX_KEYS 8

typedef struct
{
    int target;
    int keys[MAX_KEYS];
    int count;
} RawBind;

static RawBind binds[MAX_BINDS];
static int bindCount;

// Names as typed in the ini. Letters and digits are single characters and
// are handled before this table.
static const struct
{
    const char *name;
    int vk;
} namedKeys[] = {
    {"NONE", 0},
    {"LBUTTON", VK_LBUTTON}, {"RBUTTON", VK_RBUTTON}, {"MBUTTON", VK_MBUTTON},
    {"XBUTTON1", VK_XBUTTON1}, {"XBUTTON2", VK_XBUTTON2},
    {"BACKSPACE", VK_BACK}, {"BKSP", VK_BACK},
    {"TAB", VK_TAB},
    {"ENTER", VK_RETURN}, {"RETURN", VK_RETURN},
    {"ESC", VK_ESCAPE}, {"ESCAPE", VK_ESCAPE},
    {"SPACE", VK_SPACE},
    {"PAGEUP", VK_PRIOR}, {"PRIOR", VK_PRIOR},
    {"PAGEDOWN", VK_NEXT}, {"NEXT", VK_NEXT},
    {"HOME", VK_HOME}, {"END", VK_END},
    {"INSERT", VK_INSERT}, {"DELETE", VK_DELETE}, {"DEL", VK_DELETE},
    {"UP", VK_UP}, {"DOWN", VK_DOWN}, {"LEFT", VK_LEFT}, {"RIGHT", VK_RIGHT},
    {"LSHIFT", VK_LSHIFT}, {"RSHIFT", VK_RSHIFT},
    {"LCTRL", VK_LCONTROL}, {"RCTRL", VK_RCONTROL},
    {"LALT", VK_LMENU}, {"RALT", VK_RMENU},
    {"MULTIPLY", VK_MULTIPLY}, {"ADD", VK_ADD}, {"SUBTRACT", VK_SUBTRACT},
    {"DECIMAL", VK_DECIMAL}, {"DIVIDE", VK_DIVIDE},
    {"NUM0", VK_NUMPAD0}, {"NUM1", VK_NUMPAD1}, {"NUM2", VK_NUMPAD2}, {"NUM3", VK_NUMPAD3},
    {"NUM4", VK_NUMPAD4}, {"NUM5", VK_NUMPAD5}, {"NUM6", VK_NUMPAD6}, {"NUM7", VK_NUMPAD7},
    {"NUM8", VK_NUMPAD8}, {"NUM9", VK_NUMPAD9},
    {"NUMPAD0", VK_NUMPAD0}, {"NUMPAD1", VK_NUMPAD1}, {"NUMPAD2", VK_NUMPAD2}, {"NUMPAD3", VK_NUMPAD3},
    {"NUMPAD4", VK_NUMPAD4}, {"NUMPAD5", VK_NUMPAD5}, {"NUMPAD6", VK_NUMPAD6}, {"NUMPAD7", VK_NUMPAD7},
    {"NUMPAD8", VK_NUMPAD8}, {"NUMPAD9", VK_NUMPAD9},
    {"F1", VK_F1}, {"F2", VK_F2}, {"F3", VK_F3}, {"F4", VK_F4},
    {"F5", VK_F5}, {"F6", VK_F6}, {"F7", VK_F7}, {"F8", VK_F8},
    {"F9", VK_F9}, {"F10", VK_F10}, {"F11", VK_F11}, {"F12", VK_F12},
};
#define NAMED_KEYS (sizeof(namedKeys) / sizeof(namedKeys[0]))

static void trim(char *s)
{
    char *p = s;
    size_t n;
    while (*p == ' ' || *p == '\t')
        p++;
    if (p != s)
        memmove(s, p, strlen(p) + 1);
    n = strlen(s);
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n'))
        s[--n] = 0;
}

// A key name to its virtual-key code; 0 when it is not one.
static int keyFromName(char *name)
{
    trim(name);
    if (name[0] && !name[1])
    {
        char c = name[0];
        if (c >= 'a' && c <= 'z')
            return c - 'a' + 'A';
        if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))
            return c;
    }
    for (size_t i = 0; i < NAMED_KEYS; i++)
        if (!_stricmp(name, namedKeys[i].name))
            return namedKeys[i].vk;
    return 0;
}

void g7RawControlsLoad(const char *explicitPath)
{
    char path[MAX_PATH];
    const char *use = explicitPath;
    IniConfig *ini;
    IniSection *sec;

    if (!use || !*use)
        use = getenv("LL_RAWCONTROLS");
    if (use && *use)
        snprintf(path, sizeof(path), "%s", use);
    else
        snprintf(path, sizeof(path), "rawcontrols.ini");
    ini = iniLoad(path);
    if (!ini)
    {
        // Only worth a line when the file was asked for explicitly.
        if (explicitPath && *explicitPath)
            lxLog("g7: rawcontrols: %s not found, the built-in keys stay\n", path);
        return;
    }
    sec = iniGetSection(ini, "RawControls");
    if (!sec)
    {
        lxLog("g7: rawcontrols: %s has no [RawControls] section, ignored\n", path);
        iniFree(ini);
        return;
    }
    bindCount = 0;
    for (int i = 0; i < sec->numPairs && bindCount < MAX_BINDS; i++)
    {
        char *line = _strdup(sec->pairs[i].value ? sec->pairs[i].value : "");
        int target = keyFromName(sec->pairs[i].key);
        RawBind *b;
        char *tok;
        char *comment;

        // The key list only: an inline "; ..." is a note, not a key.
        if ((comment = strpbrk(line, ";#")))
            *comment = 0;

        if (!target)
        {
            lxLog("g7: rawcontrols: %s: unknown key \"%s\", line ignored\n", path, sec->pairs[i].key);
            free(line);
            continue;
        }
        b = &binds[bindCount];
        b->target = target;
        b->count = 0;
        for (tok = strtok(line, ","); tok && b->count < MAX_KEYS; tok = strtok(NULL, ","))
        {
            trim(tok);
            if (!*tok)
                continue;
            if (!_stricmp(tok, "none"))
            {
                b->count = 0; // unbound: the built-in key stops answering
                continue;
            }
            int k = keyFromName(tok);
            if (!k)
            {
                lxLog("g7: rawcontrols: %s: unknown key \"%s\" for \"%s\", ignored\n", path, tok, sec->pairs[i].key);
                continue;
            }
            b->keys[b->count++] = k;
        }
        bindCount++;
        free(line);
    }
    lxLog("g7: rawcontrols: %s rebound %d keys\n", path, bindCount);
    iniFree(ini);
}

int g7KeyDown(int vk)
{
    for (int i = 0; i < bindCount; i++)
        if (binds[i].target == vk)
        {
            for (int k = 0; k < binds[i].count; k++)
                if (GetAsyncKeyState(binds[i].keys[k]) & 0x8000)
                    return 0x8000;
            return 0;
        }
    return GetAsyncKeyState(vk);
}
