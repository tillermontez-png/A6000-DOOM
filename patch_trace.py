#!/usr/bin/env python3
# Build #10 diagnostic instrumentation for doomgeneric (pinned commit).
# The crash is INSIDE D_DoomMain (build #9 pinned it: last marker was G02,
# i.e. doomgeneric_Create reached D_DoomMain and never returned). This script
# wraps each top-level call in doomgeneric_Create / D_DoomMain / D_DoomLoop with
# dc_trace("> TAG") / dc_trace("< TAG") so the last marker on the card tells us
# the exact stage that dies, and hooks I_Error() to capture its message (Doom's
# I_Error ends in exit(-1), which looks like a crash on this camera).
#
# dc_trace lives in doomgeneric_camera.c (external linkage, routed through Java).
# Count mismatches are WARNINGS, not errors: upstream may drift from the counts
# verified by Astra, but the markers that DO match still help, and a partial
# instrument is far better than a failed build.
from pathlib import Path
import re
import sys

root = Path("jni/doomgeneric")

decl = "extern void dc_trace(const char *s);\n"


def read(name):
    return (root / name).read_text(encoding="utf-8", errors="replace")


def write(name, source):
    (root / name).write_text(decl + source, encoding="utf-8")


def mark(source, signature, prefix, names, expected):
    try:
        a = source.index(signature + "\n{")
    except ValueError:
        print("WARN: signature not found: %r (skipped)" % signature)
        return source
    b = source.index("\n}", a)

    pattern = (
        r"(?m)^[ \t]*(?:\w+ = )?("
        + "|".join(names.split())
        + r")[ \t]*\(.*\);[ \t]*(?=//|$)"
    )

    def wrap(m):
        line = source.count("\n", 0, a + m.start()) + 1
        tag = "%s:%d %s" % (prefix, line, m.group(1))
        return ('{ dc_trace("> ' + tag + '"); '
                + m.group(0).strip()
                + ' dc_trace("< ' + tag + '"); }')

    body, count = re.subn(pattern, wrap, source[a:b])
    if count != expected:
        print("WARN: %s expected %d, got %d (continuing)" % (signature, expected, count))
    else:
        print("%s: instrumented %d calls" % (prefix, count))
    return source[:a] + body + source[b:]


# ---- doomgeneric_Create
g = read("doomgeneric.c")
g = mark(
    g,
    "void doomgeneric_Create(int argc, char **argv)",
    "G",
    "M_FindResponseFile malloc DG_Init D_DoomMain",
    4,
)
write("doomgeneric.c", g)

# ---- D_DoomMain + D_DoomLoop
d = read("d_main.c")
d = mark(
    d,
    "void D_DoomMain (void)",
    "D",
    """
    I_AtExit I_PrintBanner DEH_printf Z_Init M_CheckParm I_DisplayFPSDots
    M_SetConfigDir V_Init M_SetConfigFilenames D_BindVariables M_LoadDefaults
    D_FindIWAD D_AddFile W_CheckCorrectIWAD D_IdentifyVersion InitGameVersion
    W_ParseCommandLine W_GenerateHashTable D_SetGameDescription M_GetSaveGameDir
    I_PrintStartupBanner PrintDehackedBanners I_CheckIsScreensaver I_InitTimer
    I_InitJoystick I_InitSound I_InitMusic D_ConnectNetGame M_Init R_Init P_Init
    S_Init D_CheckNetGame PrintGameVersion HU_Init ST_Init D_StartTitle D_DoomLoop
    """,
    63,
)
d = mark(
    d,
    "void D_DoomLoop (void)",
    "L",
    """
    TryRunTics I_SetWindowTitle I_GraphicsCheckCommandLine I_SetGrabMouseCallback
    I_InitGraphics I_EnableLoadingDisk V_RestoreBuffer R_ExecuteSetViewSize
    D_StartGameLoop doomgeneric_Tick
    """,
    10,
)

# ---- Build #11: D_BindVariables body (crash is inside this function)
d = mark(
    d,
    "void D_BindVariables(void)",
    "B",
    """
    M_ApplyPlatformDefaults I_BindVideoVariables I_BindJoystickVariables
    I_BindSoundVariables M_BindBaseControls M_BindWeaponControls
    M_BindMapControls M_BindMenuControls M_BindChatControls NET_BindVariables
    M_BindVariable M_snprintf
    """,
    22,
)
write("d_main.c", d)

# ---- Build #11: joystick nested bindings (prime suspect)
j = read("i_joystick.c")
j = mark(
    j,
    "void I_BindJoystickVariables(void)",
    "J",
    "M_BindVariable M_snprintf",
    10,
)
write("i_joystick.c", j)

# ---- Build #11: log every config binding BY NAME (pinpoints the exact variable)
c = read("m_config.c")
anchor = "    variable = GetDefaultForName(name);"
try:
    start = c.index("void M_BindVariable(char *name, void *location)\n{")
    end = c.index("\n}", start)
    body = c[start:end]
    if body.count(anchor) != 1:
        print("WARN: M_BindVariable anchor mismatch (skipped)")
    else:
        body = body.replace(
            anchor,
            '    dc_trace("> C:lookup");\n'
            '    dc_trace(name ? name : "NULL CONFIG NAME");\n'
            + anchor + '\n'
            '    dc_trace("< C:lookup");',
            1,
        )
        c = c[:start] + body + c[end:]
        write("m_config.c", c)
        print("C: config lookup tracing inserted")
except ValueError:
    print("WARN: M_BindVariable signature missing (skipped)")

# ---- I_Error capture (critical: the "crash" may be a clean I_Error+exit)
i = read("i_system.c")
try:
    start = i.index("void I_Error (char *error, ...)")
    anchor = "    if (already_quitting)"
    pos = i.index(anchor, start)
    hook = (
        '\n    dc_trace("!!! I_ERROR ENTER");\n'
        '    {\n'
        '        char dc_msg[512];\n'
        '        va_list dc_args;\n'
        '        va_start(dc_args, error);\n'
        '        vsnprintf(dc_msg, sizeof(dc_msg), error, dc_args);\n'
        '        va_end(dc_args);\n'
        '        dc_msg[sizeof(dc_msg) - 1] = 0;\n'
        '        dc_trace(dc_msg);\n'
        '        dc_trace("!!! I_ERROR MESSAGE SAVED");\n'
        '    }\n'
    )
    i = i[:pos] + hook + i[pos:]
    write("i_system.c", i)
    print("i_system.c: I_Error hook inserted")
except ValueError:
    print("WARN: could not locate I_Error anchor; i_system.c left unpatched")
    sys.exit(1)

# ---- Build #12: force scalar (non-NEON) stores for the chat keys + markers.
# The A7S has no NEON; Clang vectorized these 4 stores into a NEON VST1 -> SIGILL.
# -mfpu=vfpv3-d16 in Android.mk already removes NEON globally; `volatile` here is
# belt-and-suspenders, and the markers confirm we pass the exact crash spot.
d12 = read("d_main.c")
old12 = """    key_multi_msgplayer[0] = HUSTR_KEYGREEN;
    key_multi_msgplayer[1] = HUSTR_KEYINDIGO;
    key_multi_msgplayer[2] = HUSTR_KEYBROWN;
    key_multi_msgplayer[3] = HUSTR_KEYRED;"""
new12 = """    dc_trace("> K12 chat keys");
    {
        volatile int *keys = key_multi_msgplayer;
        keys[0] = HUSTR_KEYGREEN;  dc_trace("K12 green OK");
        keys[1] = HUSTR_KEYINDIGO; dc_trace("K12 indigo OK");
        keys[2] = HUSTR_KEYBROWN;  dc_trace("K12 brown OK");
        keys[3] = HUSTR_KEYRED;    dc_trace("K12 red OK");
    }
    dc_trace("< K12 chat keys");"""
if d12.count(old12) != 1:
    print("WARN: K12 expected 1 block, got %d" % d12.count(old12))
else:
    d12 = d12.replace(old12, new12, 1)
    (root / "d_main.c").write_text(d12, encoding="utf-8")
    print("K12: scalar volatile chat key stores inserted")

print("DoomCam build 12 instrumentation complete")
