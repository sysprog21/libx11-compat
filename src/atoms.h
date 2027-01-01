#ifndef _ATOMS_H_
#define _ATOMS_H_

#include "X11/Xlib.h"
#include "X11/Xatom.h"
#include "net-atoms.h"

Bool isValidAtom(Atom atom);
Atom internalInternAtom(const char *atomName);
const char *getAtomName(Display *display, Atom atom);
void freeAtomStorage(void);

#endif /* _ATOMS_H_ */
