// kbm2pad - fase 1: teclado y raton USB como si fueran un mando (GoldHEN plugin)
//
// Hookea scePadRead / scePadReadState dentro del proceso del juego y mezcla en el ScePadData que recibe
// el juego lo que lee de libSceMouse y libSceKeyboard. Basado en el patron de gamepad_helper (jocover,
// GoldHEN_Plugins_Repository, GPLv3) para el hook de libScePad.
//
// Pensado para depurar: loguea a /data/GoldHEN/kbm2pad.log (y a klog) lo que pasa en cada paso.
// Se configura (opcional) con /data/GoldHEN/kbm2pad.ini, lineas clave=valor.

#include "plugin_common.h"
#include "Common.h"
#include <Patcher.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "pad.h"

// Estilo de hook, elegido en el .ini con ext=0/1 (sin recompilar):
//  ext=1 (por defecto): el patron exacto de gamepad_helper: se llama a scePadReadExt/scePadReadStateExt y se parchea su entrada.
//  ext=0: hook "normal" con HOOK_CONTINUE (trampolin del SDK), como button_swap.

attr_public const char* g_pluginName = "kbm2pad";
attr_public const char* g_pluginDesc = "USB keyboard and mouse as a gamepad";
attr_public const char* g_pluginAuth = "Sacksofon";
attr_public u32 g_pluginVersion = 0x00000103;  // 1.03

#define KBM_INI GOLDHEN_PATH "/kbm2pad.ini"
#define KBM_LOG GOLDHEN_PATH "/kbm2pad.log"

HOOK_INIT(scePadRead);
HOOK_INIT(scePadReadState);

static Patcher* scePadReadExtPatcher;
static Patcher* scePadReadStateExtPatcher;
static int g_ext = 1;
static int g_notify = 1;  // notify=1: avisos en pantalla en cada paso (para ver hasta donde llega aunque se cuelgue)
static int g_hooks = 3;   // hooks=1 solo scePadRead, 2 solo scePadReadState, 3 ambos
static int g_hooked_read = 0;
static int g_hooked_state = 0;

extern int sceSysmoduleLoadModule(uint16_t id);

// ------------------------------------------------------------------------------------------------
// Log (a fichero y a klog). Limitado para no llenar el disco ni frenar el juego.
// ------------------------------------------------------------------------------------------------
static int g_log_lines = 0;
static void kbm_log(const char* fmt, ...) {
    if (g_log_lines >= 400) return;
    g_log_lines++;
    char buf[256];
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    __builtin_va_end(ap);
    final_printf("[kbm2pad] %s\n", buf);
    FILE* f = fopen(KBM_LOG, "a");
    if (f) {
        fprintf(f, "%s\n", buf);
        if (fflush(f) == 0) fsync(fileno(f));  // v1.03: forzar a disco por si hay que apagar a la fuerza
        fclose(f);
    }
}

// Paso importante: log (con fsync) + aviso en pantalla (si notify=1)
static void kbm_step(const char* fmt, ...) {
    char buf[160];
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    __builtin_va_end(ap);
    kbm_log("%s", buf);
    if (g_notify) {
        char msg[200];
        snprintf(msg, sizeof(msg), "kbm2pad: %s", buf);
        NotifyStatic(TEX_ICON_SYSTEM, msg);
    }
}

// ------------------------------------------------------------------------------------------------
// Estructuras de libSceMouse / libSceKeyboard (mismas que ya funcionan en psbrowser)
// ------------------------------------------------------------------------------------------------
typedef struct {
    uint8_t behavior_flag;  // 1: todos los ratones como uno
    uint8_t reserved[7];
} MouseOpenParam;

typedef struct {
    uint64_t timestamp;
    uint8_t connected;
    uint8_t pad_[3];
    uint32_t buttons;  // 1 izq, 2 der, 4 central, 8 y 16 laterales
    int32_t x, y;      // movimiento desde la ultima lectura
    int32_t wheel;
    int32_t tilt;
    uint8_t reserve[8];
} MouseData;
_Static_assert(sizeof(MouseData) == 40, "SceMouseData");

typedef struct {
    uint64_t timestamp;
    uint8_t intercepted;
    uint8_t reserved1[7];
    uint8_t connected;
    uint8_t reserved2[3];
    int32_t count;   // entradas en keys (1 con un 0 si no hay ninguna)
    uint32_t lights;
    uint32_t mods;   // 1 Ctrl izq, 2 Shift izq, 4 Alt izq, 8 Win izq; x16 los derechos
    uint16_t keys[16];  // codigos USB HID
    uint8_t reserved3[32];
} KeyboardData;
_Static_assert(sizeof(KeyboardData) == 96, "SceKeyboardData");

typedef int (*fn_void_t)(void);
typedef int (*fn_open_t)(int user, int type, int index, const void* param);
typedef int (*fn_mouse_read_t)(int handle, void* data, int count);
typedef int (*fn_kb_read_t)(int handle, void* data);
typedef int (*fn_user_t)(int* userId);

static fn_void_t p_mouseInit, p_kbInit;
static fn_open_t p_mouseOpen, p_kbOpen;
static fn_mouse_read_t p_mouseRead;
static fn_kb_read_t p_kbRead;
static fn_user_t p_userInitial;

// Codigos USB HID que usamos
#define HID_A 0x04
#define HID_D 0x07
#define HID_E 0x08
#define HID_Q 0x14
#define HID_S 0x16
#define HID_W 0x1A
#define HID_ENTER 0x28
#define HID_ESC 0x29
#define HID_TAB 0x2B
#define HID_SPACE 0x2C
#define HID_F10 0x43
#define HID_RIGHT 0x4F
#define HID_LEFT 0x50
#define HID_DOWN 0x51
#define HID_UP 0x52
#define MOD_LCTRL 0x01
#define MOD_LSHIFT 0x02

// ------------------------------------------------------------------------------------------------
// Configuracion (todo en enteros: sin flotantes ni strtof)
// ------------------------------------------------------------------------------------------------
static int g_enable_mouse = 1;
static int g_enable_keyboard = 1;
static int g_sens = 60;     // decimas: 60 = cuentas del raton x 6.0 hacia el stick
static int g_dzcomp = 0;    // se suma a la inclinacion del stick para saltar la zona muerta del juego
static int g_active = 1;    // F10 lo alterna
static int g_stage = 0;     // diagnostico: -1 sin hooks, 0 solo hook, 1 cargar libs, 2 abrir raton, 3 abrir teclado, 4 completo
static int g_ini_loaded = 0;

static void load_ini(void) {
    if (g_ini_loaded) return;
    g_ini_loaded = 1;
    FILE* f = fopen(KBM_INI, "r");
    if (!f) {
        kbm_log("sin %s: valores por defecto", KBM_INI);
        return;
    }
    char line[128];
    while (fgets(line, sizeof(line), f)) {
        char* eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        const int v = atoi(eq + 1);
        if (!strcmp(line, "enableMouse")) g_enable_mouse = v;
        else if (!strcmp(line, "enableKeyboard")) g_enable_keyboard = v;
        else if (!strcmp(line, "sensitivity")) g_sens = v;
        else if (!strcmp(line, "deadzoneComp")) g_dzcomp = v;
        else if (!strcmp(line, "stage")) g_stage = v;
        else if (!strcmp(line, "ext")) g_ext = v;
        else if (!strcmp(line, "notify")) g_notify = v;
        else if (!strcmp(line, "hooks")) g_hooks = v;
    }
    fclose(f);
    kbm_log("ini: ext=%d stage=%d hooks=%d notify=%d mouse=%d teclado=%d sens=%d dzcomp=%d", g_ext, g_stage, g_hooks, g_notify, g_enable_mouse, g_enable_keyboard, g_sens, g_dzcomp);
}

// ------------------------------------------------------------------------------------------------
// Carga de librerias y apertura de dispositivos (perezosa: en la primera lectura del mando)
// ------------------------------------------------------------------------------------------------
static int load_lib(const char* name) {
    char path[256];
    int h = 0;
    kbm_log("-> carga %s", name);
    snprintf(path, sizeof(path), "/%s/common/lib/%s", sceKernelGetFsSandboxRandomWord(), name);
    int rc = sys_dynlib_load_prx(path, &h);
    if (h == 0) {
        rc = sys_dynlib_load_prx((char*)name, &h);
    }
    kbm_log("carga %s: rc=0x%x handle=%d", name, (unsigned)rc, h);
    return h;
}

static int g_libs_ready = 0;
static int g_opened_once = 0;
static int g_user = -1;
static int g_user_got = 0;
static int g_mouse = -1;
static int g_kb = -1;
static int g_mouse_inited = 0;
static int g_kb_inited = 0;
static int g_reopen = 0;

// Fase "1": solo cargar las librerias y resolver los simbolos (sin llamar a ninguna funcion de ellas)
static void load_libs(void) {
    g_libs_ready = 1;
    kbm_log("-> sysmodule 0xA9 (raton)");
    int r1 = sceSysmoduleLoadModule(0xA9);
    kbm_log("<- sysmodule 0xA9 = 0x%x", (unsigned)r1);
    kbm_log("-> sysmodule 0x106 (teclado)");
    int r2 = sceSysmoduleLoadModule(0x106);
    kbm_log("<- sysmodule 0x106 = 0x%x", (unsigned)r2);

    int hu = load_lib("libSceUserService.sprx");
    if (hu) sys_dynlib_dlsym(hu, "sceUserServiceGetInitialUser", &p_userInitial);

    int hm = load_lib("libSceMouse.sprx");
    if (hm) {
        sys_dynlib_dlsym(hm, "sceMouseInit", &p_mouseInit);
        sys_dynlib_dlsym(hm, "sceMouseOpen", &p_mouseOpen);
        sys_dynlib_dlsym(hm, "sceMouseRead", &p_mouseRead);
        kbm_log("mouse syms: init=%p open=%p read=%p", (void*)p_mouseInit, (void*)p_mouseOpen, (void*)p_mouseRead);
    }
    int hk = load_lib("libSceKeyboard.sprx");
    if (hk) {
        sys_dynlib_dlsym(hk, "sceKeyboardInit", &p_kbInit);
        sys_dynlib_dlsym(hk, "sceKeyboardOpen", &p_kbOpen);
        sys_dynlib_dlsym(hk, "sceKeyboardReadState", &p_kbRead);
        kbm_log("kb syms: init=%p open=%p read=%p", (void*)p_kbInit, (void*)p_kbOpen, (void*)p_kbRead);
    }
    kbm_log("fase 1 (cargar libs) completa");
}

// Fases 2 y 3: Init + Open (raton y teclado por separado)
static void open_devices(void) {
    if (!g_user_got) {
        g_user_got = 1;
        if (p_userInitial) {
            int u = -1;
            kbm_log("-> sceUserServiceGetInitialUser");
            int rc = p_userInitial(&u);
            kbm_log("<- GetInitialUser rc=0x%x user=%d", (unsigned)rc, u);
            g_user = u;
        }
    }
    const int users[4] = {g_user, 0xFE, -1, 0};  // 0xFE = "todos los usuarios", como en psbrowser

    if (g_stage >= 2 && g_enable_mouse && p_mouseOpen) {
        if (!g_mouse_inited && p_mouseInit) {
            g_mouse_inited = 1;
            kbm_log("-> sceMouseInit");
            int rc = p_mouseInit();
            kbm_log("<- sceMouseInit = 0x%x", (unsigned)rc);
        }
        MouseOpenParam prm = {1, {0}};
        for (int i = 0; i < 4 && g_mouse < 0; i++) {
            kbm_log("-> sceMouseOpen(user=%d)", users[i]);
            int h = p_mouseOpen(users[i], 0, 0, &prm);
            kbm_log("<- sceMouseOpen = 0x%x", (unsigned)h);
            if (h >= 0) g_mouse = h;
        }
    }
    if (g_stage >= 3 && g_enable_keyboard && p_kbOpen) {
        if (!g_kb_inited && p_kbInit) {
            g_kb_inited = 1;
            kbm_log("-> sceKeyboardInit");
            int rc = p_kbInit();
            kbm_log("<- sceKeyboardInit = 0x%x", (unsigned)rc);
        }
        for (int i = 0; i < 4 && g_kb < 0; i++) {
            kbm_log("-> sceKeyboardOpen(user=%d)", users[i]);
            int h = p_kbOpen(users[i], 0, 0, NULL);
            kbm_log("<- sceKeyboardOpen = 0x%x", (unsigned)h);
            if (h >= 0) g_kb = h;
        }
    }
}

// ------------------------------------------------------------------------------------------------
// Lectura de teclado/raton y mezcla en el ScePadData
// ------------------------------------------------------------------------------------------------
typedef struct {
    uint32_t buttons;
    int lx, ly;  // -128..127, y positivo = abajo (como el stick del mando)
    int rx, ry;
    int l2, r2;  // 0..255
} KbmOut;

static int key_down(const KeyboardData* k, uint16_t hid) {
    for (int i = 0; i < k->count && i < 16; i++)
        if (k->keys[i] == hid) return 1;
    return 0;
}

static int clampi(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

static volatile int g_busy = 0;
static int g_f10_prev = 0;
static unsigned g_calls = 0;
static int g_first_mouse_read = 1;
static int g_first_kb_read = 1;

static void poll_inputs(KbmOut* o) {
    memset(o, 0, sizeof(*o));
    if (g_stage < 1) return;  // fase 0: solo el hook, sin tocar nada mas

    if (!g_libs_ready) load_libs();
    if (g_stage >= 2) {
        if (!g_opened_once) {
            g_opened_once = 1;
            open_devices();
        } else if ((g_mouse < 0 || g_kb < 0) && ++g_reopen >= 240) {
            g_reopen = 0;  // dispositivo conectado mas tarde
            open_devices();
        }
    }
    if (g_stage < 4) return;  // hasta la fase 3 no se lee ni se mezcla nada
    g_calls++;

    int dx = 0, dy = 0, wheel = 0;
    uint32_t mb = 0;
    if (g_mouse >= 0 && p_mouseRead) {
        for (int i = 0; i < 16; i++) {
            MouseData m;
            memset(&m, 0, sizeof(m));
            if (g_first_mouse_read) kbm_log("-> primera lectura sceMouseRead");
            int n = p_mouseRead(g_mouse, &m, 1);
            if (g_first_mouse_read) {
                g_first_mouse_read = 0;
                kbm_log("<- sceMouseRead = %d", n);
            }
            if (n <= 0) break;
            dx += m.x;
            dy += m.y;
            wheel += m.wheel;
            mb = m.buttons;
        }
    }

    KeyboardData kd;
    int have_kb = 0;
    memset(&kd, 0, sizeof(kd));
    if (g_kb >= 0 && p_kbRead) {
        if (g_first_kb_read) kbm_log("-> primera lectura sceKeyboardReadState");
        int krc = p_kbRead(g_kb, &kd);
        if (g_first_kb_read) {
            g_first_kb_read = 0;
            kbm_log("<- sceKeyboardReadState = 0x%x conectado=%d count=%d", (unsigned)krc, kd.connected, kd.count);
        }
        if (krc == 0 && kd.connected) have_kb = 1;
    }

    if (have_kb) {
        const int f10 = key_down(&kd, HID_F10);
        if (f10 && !g_f10_prev) {
            g_active = !g_active;
            kbm_log("F10: kbm2pad %s", g_active ? "activo" : "desactivado");
        }
        g_f10_prev = f10;
    }

    if ((g_calls % 600) == 1)
        kbm_log("estado: lecturas=%u mouse=%d kb=%d(conectado=%d) dx=%d dy=%d btn=0x%x", g_calls, g_mouse, g_kb,
                have_kb, dx, dy, (unsigned)mb);

    if (!g_active) return;

    if (have_kb) {
        o->lx = (key_down(&kd, HID_D) ? 127 : 0) - (key_down(&kd, HID_A) ? 128 : 0);
        o->ly = (key_down(&kd, HID_S) ? 127 : 0) - (key_down(&kd, HID_W) ? 128 : 0);
        if (key_down(&kd, HID_SPACE)) o->buttons |= SCE_PAD_BUTTON_CROSS;
        if (kd.mods & MOD_LCTRL) o->buttons |= SCE_PAD_BUTTON_CIRCLE;
        if (key_down(&kd, HID_E)) o->buttons |= SCE_PAD_BUTTON_SQUARE;
        if (key_down(&kd, HID_Q)) o->buttons |= SCE_PAD_BUTTON_TRIANGLE;
        if (kd.mods & MOD_LSHIFT) o->buttons |= SCE_PAD_BUTTON_L3;
        if (key_down(&kd, HID_ENTER) || key_down(&kd, HID_ESC)) o->buttons |= SCE_PAD_BUTTON_OPTIONS;
        if (key_down(&kd, HID_TAB)) o->buttons |= SCE_PAD_BUTTON_TOUCH_PAD;
        if (key_down(&kd, HID_UP)) o->buttons |= SCE_PAD_BUTTON_UP;
        if (key_down(&kd, HID_DOWN)) o->buttons |= SCE_PAD_BUTTON_DOWN;
        if (key_down(&kd, HID_LEFT)) o->buttons |= SCE_PAD_BUTTON_LEFT;
        if (key_down(&kd, HID_RIGHT)) o->buttons |= SCE_PAD_BUTTON_RIGHT;
    }

    if (g_mouse >= 0) {
        int vx = dx * g_sens / 10;
        int vy = dy * g_sens / 10;
        if (vx) vx += (vx > 0 ? g_dzcomp : -g_dzcomp);
        if (vy) vy += (vy > 0 ? g_dzcomp : -g_dzcomp);
        o->rx = clampi(vx, -128, 127);
        o->ry = clampi(vy, -128, 127);
        if (mb & 1) o->r2 = 255, o->buttons |= SCE_PAD_BUTTON_R2;
        if (mb & 2) o->l2 = 255, o->buttons |= SCE_PAD_BUTTON_L2;
        if (mb & 4) o->buttons |= SCE_PAD_BUTTON_R3;
        if (mb & 8) o->buttons |= SCE_PAD_BUTTON_L1;
        if (mb & 16) o->buttons |= SCE_PAD_BUTTON_R1;
        if (wheel > 0) o->buttons |= SCE_PAD_BUTTON_UP;
        if (wheel < 0) o->buttons |= SCE_PAD_BUTTON_DOWN;
    }
}

static void merge_into(ScePadData* d, const KbmOut* o) {
    d->buttons |= o->buttons;
    // El stick del teclado/raton solo manda si el del mando real esta en reposo
    if (o->lx || o->ly) {
        if (d->leftStick.x > 108 && d->leftStick.x < 148 && d->leftStick.y > 108 && d->leftStick.y < 148) {
            d->leftStick.x = (uint8_t)clampi(128 + o->lx, 0, 255);
            d->leftStick.y = (uint8_t)clampi(128 + o->ly, 0, 255);
        }
    }
    if (o->rx || o->ry) {
        if (d->rightStick.x > 108 && d->rightStick.x < 148 && d->rightStick.y > 108 && d->rightStick.y < 148) {
            d->rightStick.x = (uint8_t)clampi(128 + o->rx, 0, 255);
            d->rightStick.y = (uint8_t)clampi(128 + o->ry, 0, 255);
        }
    }
    if (o->l2 > d->analogButtons.l2) d->analogButtons.l2 = (uint8_t)o->l2;
    if (o->r2 > d->analogButtons.r2) d->analogButtons.r2 = (uint8_t)o->r2;
}

static void apply(ScePadData* d, int n) {
    if (__sync_lock_test_and_set(&g_busy, 1)) return;  // otro hilo ya esta leyendo: no mezclamos esta vez
    KbmOut o;
    poll_inputs(&o);
    for (int i = 0; i < n; i++) merge_into(&d[i], &o);
    __sync_lock_release(&g_busy);
}

// ------------------------------------------------------------------------------------------------
// Hooks
// ------------------------------------------------------------------------------------------------
static int g_hook_seen = 0;

int32_t scePadReadState_hook(int32_t handle, ScePadData* pData) {
    int ret = g_ext ? scePadReadStateExt(handle, pData)
                    : HOOK_CONTINUE(scePadReadState, int (*)(int32_t, ScePadData*), handle, pData);
    if (!(g_hook_seen & 1)) {
        g_hook_seen |= 1;
        kbm_step("hook scePadReadState DISPARADO (ret=%d)", ret);
    }
    if (ret == 0 && pData) apply(pData, 1);
    return ret;
}

int32_t scePadRead_hook(int32_t handle, ScePadData* pData, int32_t num) {
    int ret = g_ext ? scePadReadExt(handle, pData, num)
                    : HOOK_CONTINUE(scePadRead, int (*)(int32_t, ScePadData*, int32_t), handle, pData, num);
    if (!(g_hook_seen & 2)) {
        g_hook_seen |= 2;
        kbm_step("hook scePadRead DISPARADO (ret=%d)", ret);
    }
    if (ret > 0 && pData) apply(pData, ret);
    return ret;
}

// ------------------------------------------------------------------------------------------------
// Entrada del plugin
// ------------------------------------------------------------------------------------------------

// Registra los primeros bytes de una funcion y dice si el primero es el esperado.
// Solo LEE memoria de codigo (no escribe nada).
static int check_bytes(const char* name, const void* fn, uint8_t expect_first) {
    const uint8_t* b = (const uint8_t*)fn;
    kbm_log("bytes %s @%p: %02x %02x %02x %02x %02x %02x %02x %02x", name, fn, b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7]);
    return b[0] == expect_first;
}

s32 attr_public plugin_load(s32 argc, const char* argv[]) {
    final_printf("[GoldHEN] <%s\\Ver.0x%08x> %s\n", g_pluginName, g_pluginVersion, __func__);
    kbm_log("== plugin_load v1.03 ==");
    boot_ver();

    struct proc_info procInfo;
    if (sys_sdk_proc_info(&procInfo) == 0) {
        kbm_log("proceso %s titleid=%s ", procInfo.name, procInfo.titleid);
    }
    load_ini();
    kbm_step("v1.03 cargado (ext=%d stage=%d hooks=%d)", g_ext, g_stage, g_hooks);
    if (g_stage < 0 || (g_hooks & 3) == 0) {
        kbm_step("sin hooks (stage=-1 o hooks=0)");
        return 0;
    }

    char module[256];
    snprintf(module, sizeof(module), "/%s/common/lib/%s", sceKernelGetFsSandboxRandomWord(), "libScePad.sprx");
    int h = 0;
    kbm_log("-> carga libScePad");
    sys_dynlib_load_prx(module, &h);
    kbm_log("<- libScePad handle=%d", h);

    if (g_ext) {
        // Antes de parchear, comprobar que el codigo es el esperado (el truco de gamepad_helper es de firmwares
        // antiguos): scePadReadExt debe empezar por B9 (mov ecx,imm32) y scePadReadStateExt por BA (mov edx,imm32).
        int ok = 1;
        if (g_hooks & 1) ok &= check_bytes("scePadReadExt", (const void*)scePadReadExt, 0xB9);
        if (g_hooks & 2) ok &= check_bytes("scePadReadStateExt", (const void*)scePadReadStateExt, 0xBA);
        if (!ok) {
            kbm_step("bytes Ext inesperados: NO parcheo ni hookeo (prueba ext=0)");
            return 0;
        }
        kbm_log("-> parches Ext");
        if (g_hooks & 1) {
            scePadReadExtPatcher = (Patcher*)malloc(sizeof(Patcher));
            Patcher_Construct(scePadReadExtPatcher);
            uint8_t xor_ecx_ecx[5] = {0x31, 0xC9, 0x90, 0x90, 0x90};
            Patcher_Install_Patch(scePadReadExtPatcher, (uint64_t)scePadReadExt, xor_ecx_ecx, sizeof(xor_ecx_ecx));
        }
        if (g_hooks & 2) {
            scePadReadStateExtPatcher = (Patcher*)malloc(sizeof(Patcher));
            Patcher_Construct(scePadReadStateExtPatcher);
            uint8_t xor_edx_edx[5] = {0x31, 0xD2, 0x90, 0x90, 0x90};
            Patcher_Install_Patch(scePadReadStateExtPatcher, (uint64_t)scePadReadStateExt, xor_edx_edx, sizeof(xor_edx_edx));
        }
        kbm_step("parches Ext aplicados");
    } else {
        kbm_log("ext=0: sin parches Ext, hook con trampolin");
    }

    if (g_hooks & 1) {
        kbm_log("-> HOOK32 scePadRead");
        HOOK32(scePadRead);
        g_hooked_read = 1;
        kbm_step("HOOK32 scePadRead ok");
    }
    if (g_hooks & 2) {
        kbm_log("-> HOOK32 scePadReadState");
        HOOK32(scePadReadState);
        g_hooked_state = 1;
        kbm_step("HOOK32 scePadReadState ok");
    }
    kbm_step("hooks instalados (F10 = on/off)");
    return 0;
}

s32 attr_public plugin_unload(s32 argc, const char* argv[]) {
    final_printf("[GoldHEN] <%s\\Ver.0x%08x> %s\n", g_pluginName, g_pluginVersion, __func__);
    if (g_hooked_read) UNHOOK(scePadRead);
    if (g_hooked_state) UNHOOK(scePadReadState);
    if (scePadReadExtPatcher) {
        Patcher_Destroy(scePadReadExtPatcher);
        free(scePadReadExtPatcher);
        scePadReadExtPatcher = NULL;
    }
    if (scePadReadStateExtPatcher) {
        Patcher_Destroy(scePadReadStateExtPatcher);
        free(scePadReadStateExtPatcher);
        scePadReadStateExtPatcher = NULL;
    }
    return 0;
}

s32 attr_module_hidden module_start(s64 argc, const void* args) { return 0; }

s32 attr_module_hidden module_stop(s64 argc, const void* args) { return 0; }
