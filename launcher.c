#include "launcher.h"
#include <graphics/gfxbase.h>
#include <graphics/text.h>
#include <libraries/asl.h>
#include <libraries/gadtools.h>
#include <proto/asl.h>
#include <proto/dos.h>
#include <proto/exec.h>
#include <proto/gadtools.h>
#include <proto/graphics.h>
#include <proto/intuition.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

struct Library *AslBase, *GadToolsBase;

enum { ID_LOAD = 1, ID_SIDE_B, ID_VIDEO, ID_AUDIO, ID_HUD, ID_PALETTE, ID_RUN };

static const char prefs_path[] = "PROGDIR:IIe060.prefs";
static const char prefs_backup[] = "PROGDIR:IIe060.prefs.bak";
static const char prefs_header[] = "IIe060 preferences 1\n";

static void launcher_message(struct Window *window, const char *message)
{
    struct EasyStruct alert = {
        sizeof alert, 0, (STRPTR)"IIe060", (STRPTR)"%s", (STRPTR)"OK"
    };
    ULONG args[] = {(ULONG)message};
    EasyRequestArgs(window, &alert, NULL, (APTR)args);
}

void launcher_error(const char *message) { launcher_message(NULL, message); }

static bool has_suffix(const char *name, const char *suffix)
{
    size_t length = strlen(name), tail = strlen(suffix);
    return length > tail && !strcasecmp(name + length - tail, suffix);
}

static bool read_pref_path(FILE *file, const char *key, char *path)
{
    char line[DISK_PATH_SIZE + 12];
    if (!fgets(line, sizeof line, file) || strncmp(line, key, strlen(key))) return false;
    char *value = line + strlen(key), *newline = strchr(value, '\n');
    if (!newline) return false;
    if (newline > value && newline[-1] == '\r') --newline;
    if (newline - value >= DISK_PATH_SIZE) return false;
    *newline = 0;
    strcpy(path, value);
    return true;
}

static void load_prefs(struct LaunchOptions *launch)
{
    FILE *file = fopen(prefs_path, "r");
    if (!file) file = fopen(prefs_backup, "r");
    if (!file) return;
    struct LaunchOptions saved = {0};
    char line[96];
    unsigned video, ahi, hud, palette;
    if (fgets(line, sizeof line, file) && !strcmp(line, prefs_header) &&
        fgets(line, sizeof line, file) &&
        sscanf(line, "video=%u audio=%u hud=%u palette=%u", &video, &ahi, &hud, &palette) == 4 &&
        video <= VIDEO_WINDOW2X && ahi <= 1 && hud <= 1 && palette < PALETTE_COUNT &&
        read_pref_path(file, "disk=", saved.image) && read_pref_path(file, "side-b=", saved.second)) {
        saved.options = (struct Options){video, ahi != 0, hud != 0, palette};
        saved.floppy = has_suffix(saved.image, ".nib");
        if (!saved.floppy && !has_suffix(saved.image, ".hdv")) saved.image[0] = 0;
        if (!saved.floppy || !has_suffix(saved.second, ".nib")) saved.second[0] = 0;
        *launch = saved;
    }
    fclose(file);
}

static bool save_prefs(const struct LaunchOptions *launch)
{
    if (strpbrk(launch->image, "\r\n") || strpbrk(launch->second, "\r\n")) return false;
    char temporary[64];
    snprintf(temporary, sizeof temporary, "PROGDIR:IIe060.prefs.%08lx", (ULONG)FindTask(NULL));
    FILE *file = fopen(temporary, "w");
    if (!file) return false;
    bool written = fprintf(file, "%svideo=%u audio=%u hud=%u palette=%u\ndisk=%s\nside-b=%s\n",
        prefs_header, (unsigned)launch->options.video, (unsigned)launch->options.ahi,
        (unsigned)launch->options.hud, launch->options.palette, launch->image, launch->second) >= 0;
    if (fclose(file)) written = false;
    if (written) {
        if (Rename((STRPTR)temporary, (CONST_STRPTR)prefs_path)) {
            DeleteFile((CONST_STRPTR)prefs_backup);
            return true;
        }
        /* AmigaDOS file systems may refuse to rename over an existing file. */
        BPTR existing = Lock((CONST_STRPTR)prefs_path, ACCESS_READ);
        if (existing) {
            UnLock(existing);
            DeleteFile((CONST_STRPTR)prefs_backup);
            if (Rename((CONST_STRPTR)prefs_path, (CONST_STRPTR)prefs_backup)) {
                if (Rename((STRPTR)temporary, (CONST_STRPTR)prefs_path)) {
                    DeleteFile((CONST_STRPTR)prefs_backup);
                    return true;
                }
                Rename((CONST_STRPTR)prefs_backup, (CONST_STRPTR)prefs_path);
            }
        }
    }
    DeleteFile((STRPTR)temporary);
    return false;
}

static bool select_image(struct Window *window, bool side_b, const char *current, char *path)
{
    struct FileRequester *request = AllocAslRequestTags(ASL_FileRequest, TAG_DONE);
    if (!request) {
        launcher_error("Could not allocate the file requester.");
        return false;
    }
    char initial[DISK_PATH_SIZE] = "PROGDIR:";
    size_t initial_length = (const char *)FilePart((STRPTR)current) - current;
    if (initial_length && initial_length < sizeof initial) {
        memcpy(initial, current, initial_length);
        initial[initial_length] = 0;
    }
    bool chosen = false;
    if (AslRequestTags(request, ASLFR_Window, (ULONG)window, ASLFR_SleepWindow, TRUE,
            ASLFR_TitleText, (ULONG)(side_b ? "Load Disk II side B" : "Load Apple II disk image"),
            ASLFR_InitialDrawer, (ULONG)initial, ASLFR_DoPatterns, TRUE,
            ASLFR_InitialPattern, (ULONG)(side_b ? "#?.nib" : "#?.(hdv|nib)"),
            ASLFR_RejectIcons, TRUE, TAG_DONE)) {
        const char *file = (const char *)request->fr_File;
        size_t drawer_length = strlen((const char *)request->fr_Drawer);
        char candidate[DISK_PATH_SIZE];
        if (!has_suffix(file, ".nib") && (side_b || !has_suffix(file, ".hdv"))) {
            launcher_error(side_b ? "Choose a .nib image for side B." : "Choose a .hdv or .nib image.");
        } else if (drawer_length >= sizeof candidate) {
            launcher_error("The disk image path is too long.");
        } else {
            memcpy(candidate, request->fr_Drawer, drawer_length + 1);
            if (AddPart((STRPTR)candidate, request->fr_File, sizeof candidate)) {
                strcpy(path, candidate);
                chosen = true;
            } else launcher_error("The disk image path is too long.");
        }
    }
    FreeAslRequest(request);
    return chosen;
}

int launcher_select(struct LaunchOptions *launch)
{
    static const struct NewMenu menu_layout[] = {
        {NM_TITLE, (CONST_STRPTR)"Project", NULL, 0, 0, NULL},
        {NM_ITEM, (CONST_STRPTR)"Save Prefs", (CONST_STRPTR)"S", 0, 0, NULL},
        {NM_END, NULL, NULL, 0, 0, NULL}
    };
    static const char *const video_labels[] = {"RTG", "AGA", "Window 320x240", "Window 640x480", NULL};
    static const char *const audio_labels[] = {"Paula", "AHI", NULL};
    static const char *const hud_labels[] = {"On", "Off", NULL};
    static const char *const labels[] = {"Video", "Audio", "Display HUD", "Palette"};
    const char *const *choices[] = {video_labels, audio_labels, hud_labels, palette_names};
    load_prefs(launch);
    unsigned values[] = {launch->options.video, launch->options.ahi, !launch->options.hud,
                         launch->options.palette};
    struct Screen *screen = NULL;
    struct Window *window = NULL;
    struct Menu *menu = NULL;
    bool menu_attached = false;
    struct Gadget *gadgets = NULL, *gadget, *side_button, *start_button, *image_text, *side_text;
    APTR visual = NULL;
    int result = -1;

    GadToolsBase = OpenLibrary("gadtools.library", 39);
    AslBase = OpenLibrary("asl.library", 38);
    if (!GadToolsBase || !AslBase) goto cleanup;
    screen = LockPubScreen("Workbench");
    if (!screen) goto cleanup;
    visual = GetVisualInfo(screen, TAG_DONE);
    if (!visual) goto cleanup;

    struct RastPort metrics;
    InitRastPort(&metrics);
    SetFont(&metrics, GfxBase->DefaultFont);
    struct TextAttr font;
    AskFont(&metrics, &font);
    menu = CreateMenus(menu_layout, TAG_DONE);
    if (!menu || !LayoutMenus(menu, visual, GTMN_TextAttr, (ULONG)&font, TAG_DONE)) goto cleanup;
    unsigned row = font.ta_YSize + 8;
    unsigned label_width = 0, choice_width = 0;
    for (unsigned i = 0; i < 4; ++i) {
        unsigned width = TextLength(&metrics, (CONST_STRPTR)labels[i], strlen(labels[i]));
        if (width > label_width) label_width = width;
        for (const char *const *choice = choices[i]; *choice; ++choice) {
            width = TextLength(&metrics, (CONST_STRPTR)*choice, strlen(*choice));
            if (width > choice_width) choice_width = width;
        }
    }
    unsigned inner_width = label_width + choice_width + 78;
    if (inner_width < 300) inner_width = 300;
    unsigned left = screen->WBorLeft + 10;
    unsigned top = screen->WBorTop + screen->Font->ta_YSize + 10;
    unsigned width = inner_width + screen->WBorLeft + screen->WBorRight;
    unsigned height = top + row * 7 + 34 + screen->WBorBottom;
    if (width > (unsigned)screen->Width || height > (unsigned)screen->Height) goto cleanup;

    gadget = CreateContext(&gadgets);
    if (!gadget) goto cleanup;
    struct NewGadget layout = {left, top, label_width + 24, row - 2,
                               (STRPTR)"Load...", &font, ID_LOAD, PLACETEXT_IN, visual, NULL};
    gadget = CreateGadget(BUTTON_KIND, gadget, &layout, TAG_DONE);
    if (!gadget) goto cleanup;
    layout.ng_LeftEdge = left + label_width + 32;
    layout.ng_Width = inner_width - label_width - 52;
    layout.ng_GadgetText = NULL;
    layout.ng_GadgetID = 0;
    layout.ng_Flags = 0;
    image_text = gadget = CreateGadget(TEXT_KIND, gadget, &layout,
        GTTX_Text, launch->image[0] ? (ULONG)FilePart((STRPTR)launch->image) : (ULONG)"No disk selected",
        GTTX_Clipped, TRUE, TAG_DONE);
    if (!gadget) goto cleanup;
    layout.ng_TopEdge += row + 2;
    layout.ng_LeftEdge = left;
    layout.ng_Width = label_width + 24;
    layout.ng_GadgetText = (STRPTR)"Side B...";
    layout.ng_GadgetID = ID_SIDE_B;
    layout.ng_Flags = PLACETEXT_IN;
    side_button = gadget = CreateGadget(BUTTON_KIND, gadget, &layout, GA_Disabled, !launch->floppy, TAG_DONE);
    if (!gadget) goto cleanup;
    layout.ng_LeftEdge = left + label_width + 32;
    layout.ng_Width = inner_width - label_width - 52;
    layout.ng_GadgetText = NULL;
    layout.ng_GadgetID = 0;
    layout.ng_Flags = 0;
    side_text = gadget = CreateGadget(TEXT_KIND, gadget, &layout,
        GTTX_Text, (ULONG)FilePart((STRPTR)launch->second), GTTX_Clipped, TRUE, TAG_DONE);
    if (!gadget) goto cleanup;
    layout.ng_TopEdge += 8;
    for (unsigned i = 0; i < 4; ++i) {
        layout.ng_TopEdge += row + 2;
        layout.ng_LeftEdge = left + label_width + 12;
        layout.ng_Width = inner_width - label_width - 32;
        layout.ng_GadgetText = (STRPTR)labels[i];
        layout.ng_GadgetID = ID_VIDEO + i;
        layout.ng_Flags = PLACETEXT_LEFT;
        gadget = CreateGadget(CYCLE_KIND, gadget, &layout,
            GTCY_Labels, (ULONG)choices[i], GTCY_Active, values[i], TAG_DONE);
        if (!gadget) goto cleanup;
    }
    layout.ng_TopEdge += row + 8;
    layout.ng_LeftEdge = left + inner_width - label_width - 44;
    layout.ng_Width = label_width + 24;
    layout.ng_GadgetText = (STRPTR)"Run";
    layout.ng_GadgetID = ID_RUN;
    layout.ng_Flags = PLACETEXT_IN;
    start_button = CreateGadget(BUTTON_KIND, gadget, &layout, GA_Disabled, !launch->image[0], TAG_DONE);
    if (!start_button) goto cleanup;

    window = OpenWindowTags(NULL, WA_PubScreen, (ULONG)screen,
        WA_Title, (ULONG)(IIE060_TITLE " by Estrayk"),
        WA_Left, (screen->Width - width) / 2, WA_Top, (screen->Height - height) / 2,
        WA_Width, width, WA_Height, height, WA_Gadgets, (ULONG)gadgets,
        WA_Activate, TRUE, WA_DragBar, TRUE, WA_DepthGadget, TRUE, WA_CloseGadget, TRUE,
        WA_SimpleRefresh, TRUE, WA_AutoAdjust, TRUE,
        WA_IDCMP, BUTTONIDCMP | CYCLEIDCMP | IDCMP_CLOSEWINDOW | IDCMP_REFRESHWINDOW | IDCMP_MENUPICK,
        TAG_DONE);
    if (!window) goto cleanup;
    menu_attached = SetMenuStrip(window, menu);
    if (!menu_attached) goto cleanup;
    GT_RefreshWindow(window, NULL);
    for (;;) {
        ULONG signals = Wait((1UL << window->UserPort->mp_SigBit) | SIGBREAKF_CTRL_C);
        if (signals & SIGBREAKF_CTRL_C) goto cancelled;
        struct IntuiMessage *message;
        while ((message = GT_GetIMsg(window->UserPort))) {
            ULONG type = message->Class;
            UWORD code = message->Code;
            UWORD id = type == IDCMP_GADGETUP ? ((struct Gadget *)message->IAddress)->GadgetID : 0;
            GT_ReplyIMsg(message);
            if (type == IDCMP_CLOSEWINDOW) goto cancelled;
            if (type == IDCMP_REFRESHWINDOW) {
                GT_BeginRefresh(window);
                GT_EndRefresh(window, TRUE);
            }
            if (id >= ID_VIDEO && id <= ID_PALETTE) {
                values[id - ID_VIDEO] = code;
                launch->options = (struct Options){values[0], values[1] != 0, values[2] == 0, values[3]};
            }
            if (type == IDCMP_MENUPICK && code != MENUNULL && MENUNUM(code) == 0 && ITEMNUM(code) == 0)
                launcher_message(window, save_prefs(launch) ?
                    "Saved IIe060.prefs next to the executable." :
                    "Could not save IIe060.prefs next to the executable.");
            if (id == ID_LOAD && select_image(window, false, launch->image, launch->image)) {
                launch->floppy = has_suffix(launch->image, ".nib");
                launch->second[0] = 0;
                GT_SetGadgetAttrs(image_text, window, NULL,
                    GTTX_Text, (ULONG)FilePart((STRPTR)launch->image), TAG_DONE);
                GT_SetGadgetAttrs(side_text, window, NULL, GTTX_Text, (ULONG)"", TAG_DONE);
                GT_SetGadgetAttrs(side_button, window, NULL, GA_Disabled, !launch->floppy, TAG_DONE);
                GT_SetGadgetAttrs(start_button, window, NULL, GA_Disabled, FALSE, TAG_DONE);
            }
            if (id == ID_SIDE_B && launch->floppy &&
                select_image(window, true, launch->image, launch->second))
                GT_SetGadgetAttrs(side_text, window, NULL,
                    GTTX_Text, (ULONG)FilePart((STRPTR)launch->second), TAG_DONE);
            if (id == ID_RUN && launch->image[0]) {
                result = 1;
                goto cleanup;
            }
        }
    }
cancelled:
    result = 0;
cleanup:
    if (menu_attached) ClearMenuStrip(window);
    if (window) CloseWindow(window);
    if (menu) FreeMenus(menu);
    if (gadgets) FreeGadgets(gadgets);
    if (visual) FreeVisualInfo(visual);
    if (screen) UnlockPubScreen(NULL, screen);
    if (AslBase) CloseLibrary(AslBase);
    if (GadToolsBase) CloseLibrary(GadToolsBase);
    return result;
}
