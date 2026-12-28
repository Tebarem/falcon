#pragma once

// A Box3D world's touching contacts whose bodies move against each other (moving_contacts.c, built with
// Box3D): a scan of its own arrays, where asking b3Contact_GetData about each contact took longer than the
// step in a big heap. Contacts between resting or sleeping bodies are left out.

#include "box3d/id.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct fxMovingContact
{
    b3ContactId id;
    float speed;  // at most (m/s), one surface past the other
} fxMovingContact;

// How many slots there are to scan.
int fxContactSlots(b3WorldId world);
// Those of slots [begin, end) whose surfaces may pass each other faster than minSpeed, in `contacts` (room for
// end - begin). Several threads may scan at once, between steps.
int fxMovingContacts(b3WorldId world, float minSpeed, int begin, int end, fxMovingContact* contacts);

// How many contacts awake bodies have on the CPU. (b3World_GetCounters says so too, but adds up the memory
// and measures the trees for it: 2 ms with 40,000 bodies.)
int fxAwakeContacts(b3WorldId world);

#ifdef __cplusplus
}
#endif
