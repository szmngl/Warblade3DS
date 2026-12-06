// trainer.c (3DS port): cheats for the bottom-screen trainer (ZR opens it; port/n3ds.c draws
// it). One-shot actions change the current player at once; toggles are applied every frame.
#include <stdio.h>
#include "globals.h"
#include "game.h"

enum {
    TR_MONEY, TR_LIFE, TR_BULLETS, TR_WEAPON, TR_ARMOUR, TR_ROCKETS,
    TR_SHIELD, TR_SCOOP, TR_AUTOFIRE, TR_BULLETSPEED, TR_INVINCIBLE, TR_INFLIVES,
    TR_COUNT
};

static bool s_invincible, s_infLives;
static const char *const s_weaponNames[] = {
    "SINGLE", "DOUBLE", "TRIPLE", "QUAD", "SUPER TRIPLE", "PLASMA", "FIREBALLS", "LASER",
    "WAR.I.PLASMA"
};

#define P g_save.players[g_curPlayer]

int TrainerCount(void) { return TR_COUNT; }

// The button text for item `i`, in `buf`.
const char *TrainerLabel(int i, char *buf, int size)
{
    switch (i) {
    case TR_MONEY:       return "+10,000 money";
    case TR_LIFE:        return "+1 life";
    case TR_BULLETS:     return "Max bullets";
    case TR_WEAPON:
        snprintf(buf, size, "Weapon: %s", P.weapon >= 0 && P.weapon <= 8 ? s_weaponNames[P.weapon] : "?");
        return buf;
    case TR_ARMOUR:      return "Max armour";
    case TR_ROCKETS:     return "+10 rockets";
    case TR_SHIELD:      return "Shield 30 s";
    case TR_SCOOP:       return "Scoop 30 s";
    case TR_AUTOFIRE:    return "Super autofire";
    case TR_BULLETSPEED:
        snprintf(buf, size, "Bullet speed x%.2g", P.bulletSpeedMult > 0 ? P.bulletSpeedMult : 1.0);
        return buf;
    case TR_INVINCIBLE:  return s_invincible ? "Invincible: ON" : "Invincible: off";
    case TR_INFLIVES:    return s_infLives ? "Infinite lives: ON" : "Infinite lives: off";
    }
    return "";
}

bool TrainerIsToggleOn(int i)
{
    return (i == TR_INVINCIBLE && s_invincible) || (i == TR_INFLIVES && s_infLives);
}

void TrainerActivate(int i)
{
    const ShipDef *ship = g_shipDefs[P.ship];

    switch (i) {
    case TR_MONEY:
        P.money += 10000;
        break;
    case TR_LIFE:
        P.lives++;
        break;
    case TR_BULLETS:
        P.bullets = MAX_BULLETS;
        break;
    case TR_WEAPON:
        P.weapon = (short)(P.weapon >= 8 ? 0 : P.weapon + 1);
        break;
    case TR_ARMOUR:
        if (ship)
            P.armour = ship->baseArmour + ship->maxArmourBonus;
        break;
    case TR_ROCKETS:
        P.rockets += 10;
        break;
    case TR_SHIELD:
        P.shieldTimer = g_time + 30000;
        break;
    case TR_SCOOP:
        P.scoopTimer = g_time + 30000;
        break;
    case TR_AUTOFIRE:
        P.autofire = 1;
        P.superAuto = 1;
        P.autofireUnlocked = 1;
        P.autofireInterval = 0x19;
        break;
    case TR_BULLETSPEED:
        if (P.bulletSpeedMult < 1.0f || P.bulletSpeedMult >= 2.0f)
            P.bulletSpeedMult = 1.0f;
        else
            P.bulletSpeedMult += 0.25f;
        break;
    case TR_INVINCIBLE:
        s_invincible = !s_invincible;
        break;
    case TR_INFLIVES:
        s_infLives = !s_infLives;
        break;
    }
}

// Every frame: keeps the toggles in effect during play.
void TrainerTick(void)
{
    if (g_state != STATE_PLAYING && g_state != STATE_MALFUNCTION && g_state != STATE_GET_READY)
        return;
    if (s_invincible && (int)(P.shieldTimer - g_time) < 2000)
        P.shieldTimer = g_time + 5000;
    if (s_infLives && P.lives < 3)
        P.lives = 3;
}

// Saves settings and the profile's copy of them, as quitting from the options screen does.
// The 3DS port calls it when the HOME menu or sleep takes over (a game closed from HOME never
// reaches the game's own quit, so settings changed this run were lost). Only after the
// settings have been loaded; leaves the game's state as it was.
int g_portSaveReady;
void MergeSettings(int slot);
void WriteSettings(void);

void PortAutoSave(void)
{
    __int64 hiscore = g_hiscore;
    Account acc = g_acc;

    if (!g_portSaveReady)
        return;
    MergeSettings(g_profileIndex);
    WriteSettings();
    g_acc = acc;
    g_hiscore = hiscore;
}

// Settings that suit the 3DS, applied once to settings that come from elsewhere (a new install,
// a profile or WarBlade.inf copied from a PC): flare-lit bullets and many explosion sparks are
// too much for its graphics chip (with "Very powerful PC" otherwise, it keeps 60 fps nearly
// always). Marked as done in a field the game doesn't use, so a later choice made on the 3DS
// is kept.
#define PORT_SETTINGS_MARK 3.0f
#define PORT_SPARKS 10.0f           // the lowest the settings allow
void PortAdjustSettings(void)
{
    if (g_cfg.unusedF14c[4] == PORT_SETTINGS_MARK)
        return;
    if (g_cfg.bulletIntensity == BULLETS_FLARE_FX)
        g_cfg.bulletIntensity = BULLETS_NORMAL;
    if (g_cfg.sparks > PORT_SPARKS)
        g_cfg.sparks = PORT_SPARKS;
    g_maxSparks = ((int)g_cfg.sparks >> 1 < 5) ? 5 : (int)g_cfg.sparks >> 1;   // as the game does
    g_cfg.unusedF14c[4] = PORT_SETTINGS_MARK;
}

// A new install (no settings yet; the PC version would ask for a preset): the "Very powerful
// PC" preset's picture settings, then PortAdjustSettings.
void PortFreshSettings(void)
{
    g_cfg.borderMode = BORDER_ON;
    g_cfg.numStars = 1000.0f;
    g_cfg.sfxOn = 1;
    g_cfg.collisionDetail = COLLISION_NORMAL;
    g_cfg.bgStars = 0;
    g_cfg.unused068 = 1;
    g_cfg.particlesOn = 1;
    g_cfg.bgEnabled = 1;
    g_cfg.bgTint = BG_BRIGHTNESS_PRESET;
    g_cfg.alienBuffer = 5;
    g_cfg.bulletIntensity = BULLETS_NORMAL;
    g_cfg.sparks = PORT_SPARKS;
    g_cfg.unusedF14c[4] = 0;
    PortAdjustSettings();
}

// 3DS port: how often each bonus type has dropped since the game started, against its share of
// the drop weights, shown in the log (L+R) at the start of each level. To check whether drops
// behave as on the PC (a player saw many autofire and scoop drops in a row).
static unsigned s_drops[NUM_BONUS_WEIGHTS], s_dropTotal;
void PortLog(const char *fmt, ...);

void PortCountDrop(int k)
{
    if (k >= 0 && k < NUM_BONUS_WEIGHTS) {
        s_drops[k]++;
        s_dropTotal++;
    }
}

void PortReportDrops(void)
{
    static const struct { int k; const char *name; } shown[] = {
        { ITEM_AUTOFIRE, "autofire" }, { ITEM_SCOOP, "scoop" }, { ITEM_EXTRA_SPEED, "speed" },
        { ITEM_EXTRA_BULLET, "bullet" }, { ITEM_SHIELD, "shield" },
    };
    int total = 0, j;
    unsigned i;

    if (s_dropTotal == 0)
        return;
    for (j = 0; j < NUM_BONUS_WEIGHTS; j++)
        total += g_bonusWeight[j];
    PortLog("Drops so far: %u\n", s_dropTotal);
    for (i = 0; i < sizeof(shown) / sizeof(shown[0]); i++)
        PortLog("  %-8s %3u = %4.1f%%  (weights say %4.1f%%)\n", shown[i].name, s_drops[shown[i].k],
                100.0 * s_drops[shown[i].k] / s_dropTotal,
                total ? 100.0 * g_bonusWeight[shown[i].k] / total : 0.0);
}
