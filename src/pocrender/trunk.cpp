// Card trunk keeping and sharing. All three games keep the player's cards
// ("trunk") in a 0x1188-byte block in memory: one u16 per card from +0x0c
// (low byte = copies owned, high bits = copies in deck/side/fusion deck),
// magic 0xfba5 at +0x1182 and a checksum at +0x1184 (minus the sum of the
// first 0x8c2 u16). The card numbering is the same in all games (card_id.bin).
//
// On disk the trunk is encrypted in system.dat. On this installation none of
// the games could read it back (see FixSaves), and Joey and Kaiba share one
// system.dat, so they overwrite each other's trunk.
// So every game also keeps its decrypted trunk in `<trunk_dir>\<game>_trunk.bin`:
// once the game has loaded (or newly created) its trunk, that file becomes the
// trunk again, and cards found in the loaded trunk or in the other games'
// files are added (per card the higher number of copies). Yugi and Kaiba
// contain the pictures of the same 466 cards and take cards from each other
// (Yugi itself only shows its own 155 unless full_deck is on, then it takes
// Joey's too); Joey has all of them and takes from both. While playing, the trunk is written back
// to the file whenever it changes.
#include "pocrender.h"
#include <stdio.h>
#include <string.h>
#include <vector>
#include "../common/code_hook.h"

namespace trunk {

static const uint32_t SIZE = 0x1188, MAGIC_OFF = 0x1182, SUM_OFF = 0x1184, ENTRIES_OFF = 0x0c;
static const int CARDS = 1115;

struct Game {
    const char* name;
    uint32_t block;                 // trunk block
    uint32_t integrityJe;           // loader: "je accept" after the integrity check
    uint8_t integrityDisp;          // its jump distance (checked before patching)
    uint32_t copyAt;                // loader: copy of the decrypted trunk (Yugi/Kaiba)
    const char* takesFrom[2];       // games whose cards this one can show
};
static const Game GAMES[] = {
    { "yugi", 0xa10120, 0x462658, 0x22, 0x46267c, { "kaiba", "joey" } },
    { "kaiba", 0xa13140, 0x464b28, 0x22, 0x464b4c, { "yugi" } },
    { "joey", 0xa53cc0, 0x4832a0, 0x49, 0, { "yugi", "kaiba" } },
};
static const Game* g_game;
static bool g_fullDeck;          // Yugi shows all cards of the series (FullDeck)

// Yugi and Kaiba contain the cards of both games (pack flags 1 and 2) only.
static const uint8_t PACK[CARDS] = {
#include "cardpack.inc"
};
static std::wstring g_dir;
static std::vector<uint8_t> g_lastExport;
static std::vector<uint8_t> g_floor;           // trunk after the last restore/save

static uint16_t Sum(const uint8_t* b)
{
    uint16_t s = 0;
    for (uint32_t i = 0; i < 0x8c2; i++) s += ((const uint16_t*)b)[i];
    return s;
}

static bool Valid(const uint8_t* b)
{
    return *(const uint16_t*)(b + MAGIC_OFF) == 0xfba5 && *(const uint16_t*)(b + SUM_OFF) == (uint16_t)(0 - Sum(b));
}

static void Seal(uint8_t* b)
{
    *(uint16_t*)(b + MAGIC_OFF) = 0xfba5;
    *(uint16_t*)(b + SUM_OFF) = (uint16_t)(0 - Sum(b));
}

static int Kinds(const uint8_t* b)
{
    int n = 0;
    for (int i = 1; i < CARDS; i++) n += b[ENTRIES_OFF + i * 2] != 0;
    return n;
}

static std::wstring FileOf(const char* game)
{
    wchar_t name[64];
    swprintf_s(name, L"\\%hs_trunk.bin", game);
    return g_dir + name;
}

static bool ReadFile(const char* game, std::vector<uint8_t>& out)
{
    FILE* f = nullptr;
    if (_wfopen_s(&f, FileOf(game).c_str(), L"rb") || !f) return false;
    out.resize(SIZE);
    bool ok = fread(out.data(), 1, SIZE, f) == SIZE;
    fclose(f);
    return ok && Valid(out.data());
}

// Adds the cards of `other` to `b`; returns how many kinds got more copies.
static int Merge(uint8_t* b, const uint8_t* other)
{
    int added = 0;
    for (int i = 1; i < CARDS; i++) {
        uint8_t& own = b[ENTRIES_OFF + i * 2];
        uint8_t theirs = other[ENTRIES_OFF + i * 2];
        if (theirs > own) { own = theirs; added++; }
    }
    return added;
}

static void Export()
{
    // While playing, the game changes the block and only re-seals it when it
    // saves; export a sealed copy.
    if (*(const uint16_t*)(g_game->block + MAGIC_OFF) != 0xfba5) return;
    std::vector<uint8_t> copy((const uint8_t*)g_game->block, (const uint8_t*)g_game->block + SIZE);
    Seal(copy.data());
    if (g_lastExport == copy) return;
    std::wstring file = FileOf(g_game->name), tmp = file + L".tmp";
    FILE* f = nullptr;
    if (_wfopen_s(&f, tmp.c_str(), L"wb") || !f) return;
    bool ok = fwrite(copy.data(), 1, SIZE, f) == SIZE;
    fclose(f);
    if (ok && MoveFileExW(tmp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        g_lastExport = g_floor = copy;
        logf("trunk: saved %d different cards", Kinds(copy.data()));
    }
}

// Right after the game has its trunk: restore the kept one and add the rest.
static void Restore()
{
    uint8_t* b = (uint8_t*)g_game->block;
    std::vector<uint8_t> loaded(b, b + SIZE), kept, other;
    logf("trunk: game loaded %d different cards", Kinds(b));
    if (ReadFile(g_game->name, kept)) {
        memcpy(b, kept.data(), SIZE);
        int added = Merge(b, loaded.data());
        logf("trunk: restored %d different cards, %d more from system.dat", Kinds(b), added);
    }
    for (const char* from : g_game->takesFrom)
        if (from && (strcmp(from, "joey") || !strcmp(g_game->name, "joey") || g_fullDeck) && ReadFile(from, other)) {
            int added = Merge(b, other.data());
            if (added) logf("trunk: took %d cards from %s", added, from);
        }
    Seal(b);
    if (g_set.debug && !strcmp(g_game->name, "yugi")) {
        int owned = 0, total = 0;   // the game's own collection count
        ((void(__cdecl*)(int*, int*))0x45d9a0)(&owned, &total);
        logf("trunk: Yugi's collection: %d of %d cards", owned, total);
    }
}

// The decrypted system.dat is an 8-byte token (time stamp of the
// installation's "flcrc" registry value) followed by the trunk. The loader
// checks the token, which fails on this installation, so the games start
// with the starter deck every time and overwrite the old trunk. Accepting
// the data there is safe: the game still checks the trunk's magic and
// checksum afterwards.
// Joey drops the token before comparing it; Yugi and Kaiba only after a
// successful check, so without it they would copy the trunk 8 bytes off.
static void __cdecl Observe_Copy(uint32_t* st, uint32_t)
{
    uint8_t* buf = (uint8_t*)st[3];   // decrypted data (0x1190 bytes)
    if (!Valid(buf) && Valid(buf + 8)) memmove(buf, buf + 8, SIZE);
    if (!Valid(buf)) {
        logf("trunk: system.dat is not readable");
        return;
    }
    // Kaiba shares system.dat with Joey: drop the cards it has no pictures of.
    int dropped = 0;
    if (!g_fullDeck)
    for (int i = 1; i < CARDS; i++)
        if (!(PACK[i] & 3) && *(uint16_t*)(buf + ENTRIES_OFF + i * 2)) {
            *(uint16_t*)(buf + ENTRIES_OFF + i * 2) = 0;
            dropped++;
        }
    if (dropped) Seal(buf);
    logf("trunk: system.dat holds %d different cards (%d of Joey's left out)", Kinds(buf), dropped);
}

static void FixSaves(const Game& g)
{
    static const uint8_t copyPro[9] = { 0x8B, 0x74, 0x24, 0x0C, 0xB9, 0x62, 0x04, 0x00, 0x00 };  // mov esi,[esp+0c]; mov ecx,462
    uint8_t* jcc = (uint8_t*)g.integrityJe;
    if (jcc[0] != 0x74 || jcc[1] != g.integrityDisp ||
        (g.copyAt && !code_hook::Observe(g.copyAt, Observe_Copy, copyPro, 9))) {
        logf("trunk: save fix not applied (unexpected code)");
        return;
    }
    DWORD old;
    VirtualProtect(jcc, 1, PAGE_EXECUTE_READWRITE, &old);
    jcc[0] = 0xEB;   // je -> jmp
    VirtualProtect(jcc, 1, old, &old);
    FlushInstructionCache(GetCurrentProcess(), jcc, 2);
    logf("trunk: save fix applied");
}

// Yugi decides which cards exist for it with two masks over the card_pack.bin
// flags (1 = Yugi, 2 = Kaiba, 4 = Joey): its own cards (0x53ff00, rewards,
// collection) and those of the installed games up to it (0x53ff20, trunk and
// deck checks), both just 1 for game 0. Returning 7 makes all cards of the
// series Yugi's own, like Joey's "Full Deck" option; the card data of all
// of them is in Yugi already, poc_fulldeck.py adds Joey's pictures.
static bool FullDeck()
{
    static const uint8_t own[18] = { 0xE8, 0xDB, 0x9A, 0xEC, 0xFF, 0x8B, 0xC8, 0xBA, 0x01, 0x00, 0x00, 0x00, 0xD3, 0xE2, 0x66, 0x8B, 0xC2, 0xC3 };
    static const uint8_t upTo[20] = { 0xE8, 0xBB, 0x9A, 0xEC, 0xFF, 0x40, 0x8B, 0xC8, 0xBA, 0x01, 0x00, 0x00, 0x00, 0xD3, 0xE2, 0x4A, 0x66, 0x8B, 0xC2, 0xC3 };
    static const uint8_t all[6] = { 0xB8, 0x07, 0x00, 0x00, 0x00, 0xC3 };   // mov eax, 7; ret
    uint8_t* a = (uint8_t*)0x53ff00;
    uint8_t* b = (uint8_t*)0x53ff20;
    if (memcmp(a, own, sizeof own) || memcmp(b, upTo, sizeof upTo)) {
        logf("trunk: full deck not applied (unexpected code)");
        return false;
    }
    for (uint8_t* p : { a, b }) {
        DWORD old;
        VirtualProtect(p, sizeof all, PAGE_EXECUTE_READWRITE, &old);
        memcpy(p, all, sizeof all);
        VirtualProtect(p, sizeof all, old, &old);
        FlushInstructionCache(GetCurrentProcess(), p, sizeof all);
    }
    logf("trunk: full deck applied");
    return true;
}

void Install(const char* engine, const std::wstring& dir, bool fixSaves, bool fullDeck)
{
    for (const Game& g : GAMES)
        if (!strcmp(g.name, engine)) g_game = &g;
    if (!g_game) return;
    if (fullDeck && !strcmp(engine, "yugi")) g_fullDeck = FullDeck();
    if (fixSaves) FixSaves(*g_game);
    g_dir = dir;
    while (!g_dir.empty() && (g_dir.back() == L'\\' || g_dir.back() == L'/')) g_dir.pop_back();
    if (g_dir.empty()) g_game = nullptr;
    else logf("trunk: keeping cards in %ls", g_dir.c_str());
}

// Cards are never taken away, so fewer copies than saved mean the game has
// loaded (or recreated) its trunk again; Kaiba does that a while after the start.
static bool Reloaded()
{
    const uint8_t* b = (const uint8_t*)g_game->block;
    for (int i = 1; i < CARDS; i++)
        if (b[ENTRIES_OFF + i * 2] < g_floor[ENTRIES_OFF + i * 2]) return true;
    return false;
}

// The trunk is loaded (or created) before the first frames; once its magic is
// there, restore, then save changes now and then.
void Tick(long frame)
{
    if (!g_game || *(const uint16_t*)(g_game->block + MAGIC_OFF) != 0xfba5) return;
    if (g_floor.empty() || Reloaded()) {
        if (!g_floor.empty()) logf("trunk: game reloaded its trunk");
        Restore();
        g_floor.assign((const uint8_t*)g_game->block, (const uint8_t*)g_game->block + SIZE);
        Export();
    } else if (frame % 300 == 150) {
        Export();
    }
}

} // namespace trunk
