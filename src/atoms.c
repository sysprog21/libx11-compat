#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "atoms.h"
#include "atom-list.h"
#include "errors.h"
#include "display.h"

#define MAX_ATOM_VALUE ((Atom) UINT32_MAX)

/* Predefined atoms are 1.._NET_LAST_PREDEFINED and PredefinedAtomList holds
 * them densely in id order, so the list index is the id minus one. Interned
 * atoms get sequential ids above that, so their names live in an array indexed
 * by id. Ids only move forward across sessions (see freeAtomStorage).
 */
_Static_assert(PREDEFINED_ATOM_LIST_SIZE == _NET_LAST_PREDEFINED,
               "PredefinedAtomList must cover every predefined id densely");

static char **internedNames = NULL;
static size_t internedCount = 0;
static size_t internedCapacity = 0;
static Atom firstInternedAtom = _NET_LAST_PREDEFINED + 1;

/* Open-addressing name index over every atom, predefined and interned. Slots
 * hold atom ids (None marks an empty slot); the capacity is a power of two kept
 * at least twice the entry count. Rebuilt lazily after freeAtomStorage.
 */
static Atom *nameIndex = NULL;
static size_t nameIndexCapacity = 0;

/* Guards every table above. Growth reallocates internedNames and replaces
 * nameIndex, so a lookup on one thread must not overlap an intern on another.
 * Never held across an error handler call.
 */
static pthread_mutex_t atomLock = PTHREAD_MUTEX_INITIALIZER;

static const char *predefinedAtomName(Atom atom)
{
    /* The list stores the C identifier (e.g. "XA_PRIMARY"); the X11 atom name
     * strips the "XA_" prefix.
     */
    const char *name = PredefinedAtomList[atom - 1].name;
    return strncmp(name, "XA_", 3) == 0 ? &name[3] : name;
}

static const char *atomNameOf(Atom atom)
{
    if (atom == None)
        return NULL;
    if (atom <= _NET_LAST_PREDEFINED)
        return predefinedAtomName(atom);
    if (atom < firstInternedAtom || atom - firstInternedAtom >= internedCount)
        return NULL;
    return internedNames[atom - firstInternedAtom];
}

static size_t hashName(const char *name)
{
    /* FNV-1a. */
    size_t hash = (size_t) 2166136261u;
    for (const unsigned char *p = (const unsigned char *) name; *p; p++)
        hash = (hash ^ *p) * (size_t) 16777619u;
    return hash;
}

static void nameIndexInsert(Atom atom)
{
    size_t mask = nameIndexCapacity - 1;
    size_t slot = hashName(atomNameOf(atom)) & mask;
    while (nameIndex[slot] != None)
        slot = (slot + 1) & mask;
    nameIndex[slot] = atom;
}

/* Make room for one more entry, building the index on first use. False on out
 * of memory, leaving the old index intact.
 */
static Bool nameIndexReserve(void)
{
    size_t total = _NET_LAST_PREDEFINED + internedCount + 1;
    if (nameIndex && total * 2 <= nameIndexCapacity)
        return True;
    size_t capacity = nameIndexCapacity ? nameIndexCapacity : 512;
    while (total * 2 > capacity)
        capacity *= 2;
    Atom *grown = calloc(capacity, sizeof(*grown));
    if (!grown)
        return False;
    free(nameIndex);
    nameIndex = grown;
    nameIndexCapacity = capacity;
    for (Atom atom = 1; atom <= _NET_LAST_PREDEFINED; atom++)
        nameIndexInsert(atom);
    for (size_t i = 0; i < internedCount; i++)
        nameIndexInsert(firstInternedAtom + i);
    return True;
}

static Atom nameIndexLookup(const char *name)
{
    if (!nameIndex && !nameIndexReserve())
        return None;
    size_t mask = nameIndexCapacity - 1;
    for (size_t slot = hashName(name) & mask; nameIndex[slot] != None;
         slot = (slot + 1) & mask) {
        if (strcmp(atomNameOf(nameIndex[slot]), name) == 0)
            return nameIndex[slot];
    }
    return None;
}

static Atom findAtomByName(const char *name)
{
    Atom atom = nameIndexLookup(name);
    if (atom != None || strncmp(name, "XA_", 3) != 0)
        return atom;

    /* A predefined atom also answers to its C identifier, "XA_PRIMARY" as well
     * as "PRIMARY".
     */
    atom = nameIndexLookup(name + 3);
    if (atom != None && atom <= _NET_LAST_PREDEFINED &&
        strncmp(PredefinedAtomList[atom - 1].name, "XA_", 3) == 0)
        return atom;
    return None;
}

const char *getAtomName(Display *display, Atom atom)
{
    (void) display;

    /* Names are never freed while their session lives, so the pointer stays
     * valid after the lock drops; only the array holding it can move. The
     * predefined table is constant and needs no lock at all.
     */
    if (atom <= _NET_LAST_PREDEFINED)
        return atomNameOf(atom);
    pthread_mutex_lock(&atomLock);
    const char *name = atomNameOf(atom);
    pthread_mutex_unlock(&atomLock);
    return name;
}

Bool isValidAtom(Atom atom)
{
    return atom <= MAX_ATOM_VALUE && getAtomName(NULL, atom) ? True : False;
}

/* Drops every dynamically interned atom on the last XCloseDisplay.
 *
 * The id counter is deliberately NOT rewound to _NET_LAST_PREDEFINED here. It
 * only ever moves forward, so an id cached by a client (or by a module that
 * skipped the re-resolve convention) across a close/reopen resolves to nothing
 * and fails visibly. Rewinding would hand that same id to an unrelated atom in
 * the next session, turning a dead reference into a silently wrong one. The
 * cost is that a process cycling displays burns ids monotonically, which is
 * bounded by MAX_ATOM_VALUE and irrelevant in practice.
 */
void freeAtomStorage()
{
    pthread_mutex_lock(&atomLock);
    for (size_t i = 0; i < internedCount; i++)
        free(internedNames[i]);
    free(internedNames);
    internedNames = NULL;
    firstInternedAtom += internedCount;
    internedCount = 0;
    internedCapacity = 0;
    free(nameIndex);
    nameIndex = NULL;
    nameIndexCapacity = 0;
    pthread_mutex_unlock(&atomLock);
}

char *XGetAtomName(Display *display, Atom atom)
{
    // https://tronche.com/gui/x/xlib/window-information/XGetAtomName.html
    SET_X_SERVER_REQUEST(display, X_GetAtomName);
    const char *atomName = getAtomName(display, atom);
    if (!atomName) {
        handleError(0, display, None, 0, BadAtom, 0);
        return NULL;
    }
    char *result = strdup(atomName);
    if (!result)
        handleOutOfMemory(0, display, 0, 0);
    return result;
}

/* Returns a nonzero status if names are returned for all of the atoms;
 * otherwise, it returns zero.
 */
Status XGetAtomNames(Display *dpy, Atom *atoms, int count, char **names_return)
{
    // https://tronche.com/gui/x/xlib/window-information/XGetAtomNames.html
    int returned_names = 0;
    for (int i = 0; i < count; ++i) {
        char *name = XGetAtomName(dpy, atoms[i]);
        if (name)
            returned_names++;
        names_return[i] = name;
    }
    return returned_names == count ? 1 : 0;
}

static Atom internAtomLocked(const char *atomName,
                             Bool only_if_exists,
                             Bool *outOfMemory)
{
    if (outOfMemory)
        *outOfMemory = False;
    Atom existing = findAtomByName(atomName);
    if (existing != None)
        return existing;
    if (only_if_exists)
        return None;

    // A lookup that could not build the index is not a miss: interning now
    // could hand an existing name a second id.
    if (!nameIndex)
        goto oom;

    Atom atom = firstInternedAtom + internedCount;
    if (atom > MAX_ATOM_VALUE || !nameIndexReserve())
        goto oom;
    if (internedCount == internedCapacity) {
        size_t capacity = internedCapacity ? internedCapacity * 2 : 64;
        char **grown = realloc(internedNames, capacity * sizeof(*grown));
        if (!grown)
            goto oom;
        internedNames = grown;
        internedCapacity = capacity;
    }
    char *name = strdup(atomName);
    if (!name)
        goto oom;
    internedNames[internedCount++] = name;
    nameIndexInsert(atom);
    return atom;

oom:
    if (outOfMemory)
        *outOfMemory = True;
    return None;
}

static Atom _internAtom(const char *atomName,
                        Bool only_if_exists,
                        Bool *outOfMemory)
{
    pthread_mutex_lock(&atomLock);
    Atom atom = internAtomLocked(atomName, only_if_exists, outOfMemory);
    pthread_mutex_unlock(&atomLock);
    return atom;
}

Atom internalInternAtom(const char *atomName)
{
    return _internAtom(atomName, False, NULL);
}

Atom XInternAtom(Display *display, _Xconst char *atom_name, Bool only_if_exists)
{
    // https://tronche.com/gui/x/xlib/window-information/XInternAtom.html
    SET_X_SERVER_REQUEST(display, X_InternAtom);
    if (!atom_name) {
        handleError(0, display, None, 0, BadName, 0);
        return None;
    }
    Bool outOfMemory;
    Atom result = _internAtom(atom_name, only_if_exists, &outOfMemory);
    if (outOfMemory)
        handleOutOfMemory(0, display, 0, 0);
    return result;
}

Status XInternAtoms(Display *dpy,
                    char **names,
                    int count,
                    Bool onlyIfExists,
                    Atom *atoms_return)
{
    // This function returns a nonzero status if atoms are returned for all of
    // the names; otherwise, it returns zero.
    int returned_atoms = 0;
    for (int i = 0; i < count; ++i) {
        Atom atom = XInternAtom(dpy, names[i], onlyIfExists);
        if (atom != None)
            returned_atoms++;
        atoms_return[i] = atom;
    }
    return returned_atoms == count ? 1 : 0;
}
