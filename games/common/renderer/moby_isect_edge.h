/* games/common/renderer/moby_isect_edge.h - the shared edge of a moby face
 * pair from the coincidence map of one face onto the other.
 *
 * The map holds, per vertex of the first face, the index of the second
 * face's vertex at the same position, or -1. With two entries set, the pair
 * shares an edge only when the two entries name two distinct vertices of the
 * second face: a first face with two vertices at one position maps both onto
 * the same vertex, and the second face's free vertex 3 - m[i0] - m[i1] is
 * then 3 - 2j, outside 0..2 for j = 0 and j = 2.
 *
 * Header-only, so the edge choice is unit-tested on maps alone
 * (tests/unit/moby_isect_edge_test.c). */
#ifndef OPENPETE_MOBY_ISECT_EDGE_H
#define OPENPETE_MOBY_ISECT_EDGE_H

/** @brief Find the shared edge and each face's free vertex from a coincidence map with two entries set.
 *
 * @param m The coincidence map of the first face onto the second: per vertex
 *          of the first, the second face's vertex at its position, or -1.
 * @param fa Receives the first face's free vertex (its unmapped one).
 * @param i0 Receives the first face's first edge vertex, (fa + 1) % 3.
 * @param i1 Receives the first face's second edge vertex, (fa + 2) % 3.
 * @param fb Receives the second face's free vertex, the one neither edge
 *           vertex maps to.
 * @return 1 when the edge vertices map to two distinct vertices of the
 *         second face, each in 0..2; else 0, and only fa, i0 and i1 are
 *         written. */
static inline int moby_isect_shared_edge(const int m[3], int* fa, int* i0, int* i1, int* fb) {
    *fa = m[0] < 0 ? 0 : m[1] < 0 ? 1 : 2;
    *i0 = (*fa + 1) % 3;
    *i1 = (*fa + 2) % 3;
    const int j0 = m[*i0], j1 = m[*i1];
    if (j0 < 0 || j0 > 2 || j1 < 0 || j1 > 2 || j0 == j1) return 0;
    *fb = 3 - j0 - j1;
    return 1;
}

#endif
