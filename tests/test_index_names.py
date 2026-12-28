"""Who each face is (#679): the image index worker names every face once, from iCloud's reference pictures and the
faces somebody confirmed in Apple Photos, and stores the names for the app to look up. With invented people and
vectors; tests/test_index_model.py runs the real face models.

Naming needs numpy, as the worker has in its own environment: CMakeLists.txt runs this with it, and elsewhere it skips."""
from __future__ import annotations

import contextlib
import io
import json
import os
from pathlib import Path
import shutil
import sqlite3
import subprocess
import sys
import tracemalloc
import unittest
from unittest import mock

from index_worker import HAS_NUMPY, WorkerTest, chitra_index, naming

if HAS_NUMPY:
    import numpy as np

YEAR_MS = 365.25 * 86400e3
NOBODY = -1


def unit(*values) -> np.ndarray:
    v = np.array(values, np.float32)
    return v / np.linalg.norm(v)


def like(base: np.ndarray, likeness: float, away: np.ndarray) -> np.ndarray:
    """A vector this alike to `base` (of unit length), turned towards `away` (at right angles to it)."""
    return (likeness * base + np.sqrt(1 - likeness ** 2) * away).astype(np.float32)


def axis(i: int, dim: int = 16) -> np.ndarray:
    v = np.zeros(dim, np.float32)
    v[i] = 1
    return v


class Faces:
    """Faces to name, one photo each unless said, and the people's reference pictures."""

    def __init__(self):
        self.vectors, self.years, self.photos = [], [], []
        self.refs, self.ref_person = [], []

    def add(self, vector, year: float, photo: int | None = None) -> int:
        self.vectors.append(vector)
        self.years.append(year)
        self.photos.append(len(self.photos) + 1000 if photo is None else photo)
        return len(self.vectors) - 1

    def ref(self, vector, person: int) -> None:
        self.refs.append(vector)
        self.ref_person.append(person)

    def name(self, labels=(), nots=(), people=2):
        return chitra_index.name_faces(np.array(self.vectors), np.array(self.years, np.float64), np.array(self.photos),
                                       np.array(self.refs, np.float32).reshape(-1, len(self.vectors[0])), self.ref_person,
                                       list(labels), list(nots), people)


def siblings() -> tuple[Faces, list[int], list[int]]:
    """A and B look alike as babies, four years apart. A's reference picture is of A as a baby, B's of B older. The
    faces of baby B are more like A's picture than like B's: today's rule gives them to A."""
    faces = Faces()
    baby, older = axis(0), axis(1)
    rng = np.random.default_rng(1)

    def near(base, likeness):
        away = rng.normal(size=16).astype(np.float32)
        away -= away.dot(base) * base
        return like(base, likeness, away / np.linalg.norm(away))

    a_picture = near(baby, 0.97)
    faces.ref(a_picture, 0)
    faces.ref(older, 1)
    a = [faces.add(near(a_picture, 0.97), 2020.2 + 0.02 * i) for i in range(8)]
    b = [faces.add(near(baby, 0.9), 2024.6 + 0.02 * i) for i in range(8)]
    for i in range(6):
        faces.add(near(older, 0.95), 2026.5 + 0.02 * i)
    return faces, a, b


@unittest.skipUnless(HAS_NUMPY, "naming the faces needs numpy")
class NameFacesTest(unittest.TestCase):
    def test_a_confirmed_face_names_its_look_alikes_of_those_months(self):
        faces, a, b = siblings()
        today, _ = faces.name()
        self.assertEqual(set(today[b]), {0})  # all wrong: the gap the method closes
        owner, score = faces.name(labels=[(b[0], 1)])
        self.assertEqual((list(owner[a]), list(owner[b])), ([0] * 8, [1] * 8))
        self.assertEqual(score[b[0]], 1)  # confirmed
        self.assertTrue(all(0.65 <= s < 1 for s in score[b[1:]]), score[b])  # the strongest link to one of theirs

    def test_a_face_said_not_to_be_someone_is_never_theirs(self):
        faces, a, b = siblings()
        lone = faces.add(like(faces.refs[0], 0.9, axis(5)), 2016.0)  # like A's picture, linked to nobody
        self.assertEqual(faces.name()[0][lone], 0)
        owner, score = faces.name(nots=[(lone, 0)])
        self.assertEqual((owner[lone], score[lone]), (NOBODY, 0))
        # Also a face confirmed as B among A's look-alikes of its months, where A's name would win otherwise.
        crowd = faces.add(like(faces.refs[0], 0.95, axis(6)), 2020.3)
        owner, score = faces.name(labels=[(crowd, 1)], nots=[(crowd, 0)])
        self.assertEqual((owner[crowd], score[crowd]), (1, 1))
        self.assertEqual(list(owner[a]), [0] * 8)
        # A face said not to be A must not relay A's name on to a neighbour linked only through it.
        chain = Faces()
        seed = chain.add(axis(0), 2022.0)
        bridge = chain.add(like(axis(0), 0.75, axis(1)), 2022.1)
        far = chain.add(like(chain.vectors[bridge], 0.75, axis(2)), 2022.2)
        self.assertLess(float(chain.vectors[seed] @ chain.vectors[far]), 0.65)
        self.assertEqual(chain.name(labels=[(seed, 0)])[0][far], 0)
        owner, _ = chain.name(labels=[(seed, 0)], nots=[(bridge, 0)])
        self.assertEqual((owner[bridge], owner[far]), (NOBODY, NOBODY))

    def test_a_person_is_in_a_photo_once(self):
        faces = Faces()
        faces.ref(axis(0), 0)
        faces.ref(axis(1), 1)
        for i in range(5):  # the faces the pictures name first, years away
            faces.add(like(axis(0), 0.99, axis(8 + i)), 2010.0)
            faces.add(like(axis(1), 0.99, axis(8 + i)), 2011.0)
        surest = faces.add(like(axis(0), 0.9, axis(2)), 2020.0, photo=7)
        other = faces.add(like(axis(0), 0.55, unit(0, 0.7, 0, 1, *[0] * 12)), 2020.0, photo=7)  # a little like B too
        third = faces.add(like(axis(0), 0.5, axis(4)), 2020.0, photo=7)  # like A alone
        self.assertGreater(0.55, float(faces.vectors[other] @ axis(1)), 0.46)
        owner, score = faces.name()
        self.assertEqual(list(owner[[surest, other, third]]), [0, 1, NOBODY])
        self.assertAlmostEqual(float(score[other]), float(faces.vectors[other] @ axis(1)), places=5)

    def test_a_face_no_name_reaches_goes_by_its_nearest_reference_picture(self):
        faces = Faces()
        faces.ref(axis(0), 0)
        faces.ref(axis(1), 1)
        for i in range(6):  # the faces the pictures name first, far from the others
            faces.add(like(axis(0), 0.99, axis(8 + i)), 2010.0 + i)
        alike = faces.add(like(axis(1), 0.5, axis(3)), 2020.0)
        faint = faces.add(like(axis(1), 0.45, axis(3)), 2020.0)
        owner, score = faces.name()
        self.assertEqual(list(owner[[alike, faint]]), [1, NOBODY])
        self.assertAlmostEqual(float(score[alike]), 0.5, places=5)

    def test_two_copies_of_a_photo_are_no_more_alike_than_one(self):
        faces = Faces()
        faces.ref(axis(0), 0)
        for i in range(6):
            faces.add(like(axis(0), 0.99, axis(8 + i)), 2010.0)
        twin = like(axis(0), 0.9, axis(5)) * 1.0002  # in float16, as stored, a vector's length is off by a hair
        faces.add(twin, 2010.0)
        faces.add(twin.copy(), 2010.0)
        _, score = faces.name()
        self.assertLessEqual(float(np.max(score)), 1)

    def test_undated_photos_take_part_without_links(self):
        faces, a, b = siblings()
        undated = faces.add(like(axis(1), 0.8, axis(5)), np.nan)
        confirmed = faces.add(like(axis(0), 0.96, axis(6)), np.nan)
        owner, score = faces.name(labels=[(confirmed, 1)])
        self.assertEqual((owner[undated], owner[confirmed], score[confirmed]), (1, 1, 1))
        self.assertEqual(list(owner[a]), [0] * 8)

    def test_nobody_with_a_name_names_nothing(self):
        faces, _, _ = siblings()
        owner, score = chitra_index.name_faces(np.array(faces.vectors), np.array(faces.years), np.array(faces.photos),
                                               np.zeros((0, 16), np.float32), [], [], [], 0)
        self.assertEqual((set(owner), set(score)), ({NOBODY}, {0}))

    def test_a_face_linked_to_a_name_taken_in_its_photo_takes_its_next_best_only_as_alike_as_a_link(self):
        # Two faces of the photo are reached by A's name along links; the one that loses it is also like B's picture.
        # Having lost the name its links gave it, it takes B only as alike as a link (0.65), not by today's 0.46.
        for to_b, expected in ((0.5, NOBODY), (0.7, 1)):
            with self.subTest(to_b=to_b):
                faces = Faces()
                faces.ref(axis(0), 0)
                faces.ref(axis(1), 1)
                for i in range(5):
                    faces.add(like(axis(0), 0.99, axis(8 + i)), 2020.0)
                    faces.add(like(axis(1), 0.9, axis(2 + i)), 2020.0)  # B's own, so the loser isn't one of B's 5
                strong = faces.add(like(axis(0), 0.97, axis(13)), 2020.1, photo=7)
                weak = faces.add(0.7 * axis(0) + to_b * axis(1) + np.sqrt(1 - 0.49 - to_b ** 2) * axis(14), 2020.1,
                                 photo=7)
                owner, score = faces.name()
                self.assertEqual(list(owner[[strong, weak]]), [0, expected])
                self.assertAlmostEqual(float(score[weak]), to_b if expected == 1 else 0, places=5)  # by B's picture
                # So also when the other was confirmed as A.
                owner, score = faces.name(labels=[(strong, 0)])
                self.assertEqual((list(owner[[strong, weak]]), float(score[strong])), ([0, expected], 1))

    def test_a_face_no_name_reached_takes_its_next_best_by_todays_rule(self):
        # Both faces of the photo are most like A's picture, and nothing links them: the less alike takes B at 0.5.
        faces = Faces()
        faces.ref(axis(0), 0)
        faces.ref(axis(1), 1)
        first = faces.add(like(axis(0), 0.8, axis(5)), 2020.0, photo=7)
        second = faces.add(0.55 * axis(0) + 0.5 * axis(1) + np.sqrt(1 - 0.55 ** 2 - 0.25) * axis(6), 2020.0, photo=7)
        owner, score = faces.name()
        self.assertEqual(list(owner[[first, second]]), [0, 1])
        self.assertAlmostEqual(float(score[second]), 0.5, places=5)

    def test_faces_corrected_away_from_someone_start_no_name_of_theirs(self):
        # The five faces most like A's picture were all corrected in Photos ("Not A", or confirmed as B). A's own
        # look-alike, less like the picture, starts A's name, and it reaches a face of A that is more like B's picture.
        for correction in ("not", "someone else"):
            with self.subTest(correction):
                faces = Faces()
                faces.ref(axis(0), 0)
                faces.ref(axis(1), 1)
                corrected = [faces.add(like(axis(0), 0.95, axis(2 + i)), 2020.0) for i in range(5)]
                seed = faces.add(like(axis(0), 0.65, axis(10)), 2020.0)
                reached = faces.add(0.4 * axis(0) + 0.5 * axis(1) + np.sqrt(1 - 0.16 - 0.25) * axis(10), 2020.0)
                self.assertGreater(float(faces.vectors[reached] @ faces.vectors[seed]), 0.65)
                if correction == "not":
                    owner, score = faces.name(nots=[(f, 0) for f in corrected])
                else:
                    owner, score = faces.name(labels=[(f, 1) for f in corrected])
                self.assertEqual(list(owner[[seed, reached]]), [0, 0])
                self.assertNotIn(0, set(owner[corrected].tolist()))
                link = float(faces.vectors[reached] @ faces.vectors[seed])
                self.assertAlmostEqual(float(score[reached]), link, places=5)  # by its link to the seed

    def test_how_sure_a_name_is(self):
        faces = Faces()
        faces.ref(axis(0), 0)
        faces.ref(axis(1), 1)
        lone = faces.add(like(axis(0), 0.62, axis(5)), 2010.0)  # one of the 5 most like A's picture, linked to nothing
        undated = faces.add(like(axis(1), 0.63, axis(6)), np.nan)  # one of B's, without a date
        seeds = [faces.add(like(axis(0), 0.8, axis(8 + i)), 2020.0) for i in range(3)]  # not linked to each other
        reached = faces.add(like(axis(0), 0.9, axis(14)), 2020.1)  # linked to them, at 0.72
        faint = faces.add(like(axis(1), 0.5, axis(7)), 2030.0)  # nothing reaches it: B by the picture
        owner, score = faces.name()
        self.assertEqual(list(owner[[lone, undated, reached, faint]]), [0, 1, 0, 1])
        self.assertAlmostEqual(float(score[lone]), 0.62, places=5)
        self.assertAlmostEqual(float(score[undated]), 0.63, places=5)
        # Linked: the strongest link to a face of A's, also where the picture is more alike (0.9).
        self.assertAlmostEqual(float(score[reached]), 0.72, places=5)
        self.assertEqual([round(float(score[s]), 5) for s in seeds], [0.72] * 3)
        self.assertAlmostEqual(float(score[faint]), 0.5, places=5)

    def test_without_a_picture_or_a_confirmed_face_no_links_are_made(self):
        faces, _, _ = siblings()
        with mock.patch.object(chitra_index, "face_links", side_effect=AssertionError("linked")):
            owner, score = chitra_index.name_faces(np.array(faces.vectors), np.array(faces.years), np.array(faces.photos),
                                                   np.zeros((0, 16), np.float32), [], [], [(0, 1)], 2)
        self.assertEqual((set(owner), set(score)), ({NOBODY}, {0}))

    def test_memory_is_bounded_however_many_people_are_named(self):
        # Of 400 people, every face like one of them: once, every face by every person, several times over. Then
        # photos of 10 faces of 3 of 1,000 people, whose pictures are all alike: every face could be nearly anyone,
        # and is in a photo with others of the same person; once, every such face kept all those it could be at once.
        rng = np.random.default_rng(2)
        dim = 16
        for case, n, people, piece, at_once in (("apart", 3000, 400, 16, 8), ("crowded", 2000, 1000, 64, 64)):
            with self.subTest(case):
                if case == "apart":
                    refs = rng.normal(size=(people, dim)).astype(np.float32)
                    who, photos = rng.integers(0, people, n), np.arange(n)
                else:
                    refs = (np.ones(dim) + 0.8 * rng.normal(size=(people, dim))).astype(np.float32)
                    who = rng.integers(0, people, (n // 10, 3))[np.arange(n // 10)[:, None], rng.integers(0, 3, (n // 10, 10))].ravel()
                    photos = np.repeat(rng.permutation(n // 10), 10)
                refs /= np.linalg.norm(refs, axis=1, keepdims=True)
                vec = refs[who] + 0.1 * rng.normal(size=(n, dim)).astype(np.float32)
                vec /= np.linalg.norm(vec, axis=1, keepdims=True)
                if case == "crowded":
                    self.assertGreater(np.mean((vec @ refs.T >= 0.46).sum(1)), people / 2)
                args = vec, rng.uniform(2015, 2025, n), photos, refs, list(range(people)), [], [], people
                expected = chitra_index.name_faces(*args)
                tracemalloc.start()
                try:
                    with mock.patch.object(chitra_index, "NAME_PIECE", piece * 1024), \
                            mock.patch.object(chitra_index, "NAME_STATE", at_once * n), \
                            mock.patch.object(chitra_index, "LINK_ROWS", 64), mock.patch.object(chitra_index, "LINK_COLUMNS", 256):
                        owner, score = chitra_index.name_faces(*args)
                    _, peak = tracemalloc.get_traced_memory()
                finally:
                    tracemalloc.stop()
                self.assertTrue(np.array_equal(owner, expected[0]))
                self.assertTrue(np.allclose(score, expected[1]))
                if case == "apart":
                    self.assertGreater(np.mean(owner == who), 0.9)
                else:  # a person once a photo, whoever could be whom
                    named = owner >= 0
                    pairs = set()
                    for p, o in zip(photos[named].tolist(), owner[named].tolist()):
                        self.assertNotIn((p, o), pairs)
                        pairs.add((p, o))
                self.assertLess(peak, n * people * 4 / 2, "half of one matrix of every face by every person")

    def test_links_hold_a_few_pairs_of_each_face_however_alike_they_all_are(self):
        # A child with thousands of faces in a few months, all alike: once, every pair above the bar was kept.
        n, rows, columns = 3000, 64, 256
        vec = np.tile(axis(0), (n, 1))
        pieces = []

        def piece(a, b):
            pieces.append((len(a), len(b)))
            return a @ b.T

        with mock.patch.object(chitra_index, "LINK_ROWS", rows), mock.patch.object(chitra_index, "LINK_COLUMNS", columns), \
                mock.patch.object(chitra_index, "link_piece", piece):
            lo, hi, w = chitra_index.face_links(vec, np.full(n, 2020.0), np.arange(n))
        self.assertLessEqual(max(r for r, _ in pieces), rows)
        self.assertLessEqual(max(c for _, c in pieces), columns)
        self.assertGreater(len(lo), n)  # each found some
        self.assertLessEqual(len(lo), chitra_index.NAME_LINKS * n)
        self.assertFalse(np.any(lo == hi))

    def test_links_hold_a_piece_and_a_few_pairs_of_each_face_of_one_child(self):
        # A child with thousands of faces within half a year, each a little different: 64 million pairs, all alike
        # enough. What is held, and what is sorted, is of a piece's size and a few pairs a face, never of the pairs (#821).
        n, rows, columns = 8000, 64, 1024
        vec = (axis(0) + 0.06 * np.random.default_rng(4).normal(size=(n, 16))).astype(np.float32)
        vec /= np.linalg.norm(vec, axis=1, keepdims=True)
        self.assertGreater(float((vec[:200] @ vec.T).min()), chitra_index.NAME_STRONG)
        looked_at, strongest = [], chitra_index.strongest

        def count(row, at, like):
            looked_at.append(len(row))
            return strongest(row, at, like)

        for case, faces in ("near", vec), ("the same", np.tile(axis(0), (n, 1))):
            with self.subTest(case), mock.patch.object(chitra_index, "LINK_ROWS", rows), \
                    mock.patch.object(chitra_index, "LINK_COLUMNS", columns), \
                    mock.patch.object(chitra_index, "strongest", count):
                looked_at.clear()
                tracemalloc.start()
                try:
                    lo, _, _ = chitra_index.face_links(faces, np.linspace(2020, 2020.4, n), np.arange(n))
                    _, peak = tracemalloc.get_traced_memory()
                finally:
                    tracemalloc.stop()
                self.assertGreater(len(lo), 4 * n)
                self.assertLess(peak, 100 * rows * columns + 150 * chitra_index.NAME_LINKS * n, "bytes: a piece, the links")
                # Of a piece, each face's strongest and those it had.
                self.assertLessEqual(max(looked_at), 2 * chitra_index.NAME_LINKS * rows)

    def test_names_and_links_are_those_of_the_plain_method(self):
        # Every pair in one matrix and every link in another, which only a small library has room for. Ten people
        # over four years, two more nobody named, whose faces no name reaches, some faces of nobody, some without a
        # date, some corrected, several in a photo.
        rng = np.random.default_rng(3)
        n, people, dim = 900, 10, 32

        def scaled(v):
            return (v / np.linalg.norm(v, axis=-1, keepdims=True)).astype(np.float32)

        face = scaled(rng.normal(size=(people + 2, dim)))
        who = rng.integers(-3, people + 2, n)
        vec = scaled(np.where(who[:, None] >= 0, face[who], scaled(rng.normal(size=(n, dim)))) + 0.11 * rng.normal(size=(n, dim)))
        year = np.where(rng.random(n) < 0.05, np.nan, rng.uniform(2020, 2024, n))
        refs, ref_person = scaled(face[:people] + 0.1 * rng.normal(size=(people, dim))), list(range(people))
        labels = [(f, int(rng.integers(people))) for f in range(0, 200, 10)]
        nots = [(f, int(who[f])) for f in range(205, 400, 10) if 0 <= who[f] < people]
        photo = np.arange(n) // 3
        years = year.astype(np.float32)

        def links(photo):
            alike = vec @ vec.T
            alike[~(np.abs(years[:, None] - years[None]) <= 0.5) | (photo[:, None] == photo[None])] = -1
            best = np.argsort(-alike, axis=1)[:, :10]
            i, j = np.repeat(np.arange(n), 10), best.ravel()
            strong = alike[i, j] >= 0.65
            linked = np.zeros((n, n), np.float32)
            linked[i[strong], j[strong]] = alike[i[strong], j[strong]]
            return np.maximum(linked, linked.T)

        for rows, columns in ((512, 8192), (100, 70)):
            with mock.patch.object(chitra_index, "LINK_ROWS", rows), mock.patch.object(chitra_index, "LINK_COLUMNS", columns):
                lo, hi, w = chitra_index.face_links(vec, year, photo)
            found = np.zeros((n, n), np.float32)
            found[lo, hi] = found[hi, lo] = w
            expected = links(photo)
            self.assertGreater(np.count_nonzero(expected), 5 * n)
            self.assertTrue(np.array_equal(found > 0, expected > 0))
            self.assertTrue(np.allclose(found, expected))

        # The names, with each face in a photo of its own: whom the links name, else the nearest picture.
        alone = np.arange(n)
        linked = links(alone)
        degree = np.maximum(linked.sum(1), 1e-9)
        pull = linked / np.sqrt(degree[:, None] * degree[None])
        likeness = vec @ refs.T
        may = np.ones((n, people), bool)
        for f, p in labels:
            may[f] = np.arange(people) == p
        for f, p in nots:
            may[f, p] = False
        start = np.zeros((n, people))
        for p in range(people):
            for f in np.argsort(-np.where(may[:, p], likeness[:, p], -9))[:5]:
                start[f, p] = likeness[f, p] * (likeness[f, p] >= 0.6)
        for f, p in labels:
            start[f] = np.arange(people) == p
        state = start
        for _ in range(40):
            state = 0.9 * pull @ state + 0.1 * start
            for f, p in nots:
                state[f, p] = 0
        likeness = np.where(may, likeness, -9)
        whole = state.sum(1)
        reached = (state.max(1) >= 1e-4) & (state.max(1) >= 0.5 * whole)
        nearest = np.where(likeness.max(1) >= 0.46, likeness.argmax(1), NOBODY)
        expected = np.where(reached, state.argmax(1), nearest)
        for f, p in labels:
            expected[f] = p
        # How sure: by the strongest link to a face of that name, if the links gave it; else by the picture; confirmed, 1.
        same = (expected[:, None] == expected[None]) & (expected[:, None] >= 0)
        by_link = np.where(same, linked, 0).max(1).clip(0.65)
        by_picture = np.where(expected >= 0, (vec @ refs.T)[alone, expected], 0)
        along = reached & linked.any(1)
        sure = np.minimum(np.where(along, by_link, by_picture), 1)
        sure[[f for f, _ in labels]] = 1
        for piece in (chitra_index.NAME_PIECE, 2000):
            with mock.patch.object(chitra_index, "NAME_PIECE", piece), mock.patch.object(chitra_index, "NAME_STATE", 7 * n):
                owner, score = chitra_index.name_faces(vec, year, alone, refs, ref_person, labels, nots, people)
            self.assertEqual(np.flatnonzero(owner != expected).tolist(), [])
            self.assertLess(float(np.abs(score - sure).max()), 1e-5)  # float32 rounding, and no more
        # Whom both would name the same, one way or the other: only the score tells them apart.
        self.assertGreater(np.count_nonzero(along & (expected == nearest) & (np.abs(by_link - by_picture) > 0.01)), 100)
        self.assertGreater(np.count_nonzero(reached), n / 2)
        self.assertGreater(np.count_nonzero(~reached & (expected >= 0)), 20)
        self.assertGreater(np.count_nonzero(expected < 0), 20)
        self.assertGreater(np.count_nonzero(linked.any(1) & (state.sum(1) == 0)), 50)  # linked, but beyond every name

    def test_names_spread_only_over_faces_a_name_can_reach(self):
        # A family of 30 faces with a reference picture, and 600 faces of others nobody named, linked among themselves
        # as much: a name never reaches those, so spreading over them is work for nothing (#821 took 6-15 s of it at
        # 300,000 faces). They keep today's rule: nobody, as they are like no picture.
        rng = np.random.default_rng(5)
        dim = 16
        family, others = axis(0, dim), axis(1, dim)

        def around(base, count):
            v = base + 0.08 * rng.normal(size=(count, dim)).astype(np.float32)
            return list(v / np.linalg.norm(v, axis=1, keepdims=True))

        faces = Faces()
        named = [faces.add(v, 2020 + 0.01 * i) for i, v in enumerate(around(family, 30))]
        strangers = [faces.add(v, 2020 + 0.0005 * i) for i, v in enumerate(around(others, 600))]
        faces.ref(family, 0)
        spread_rows = []
        matmul = np.matmul

        def counted(a, b, *args, **kwargs):
            spread_rows.append(len(a))
            return matmul(a, b, *args, **kwargs)

        with mock.patch.object(np, "matmul", counted):
            owner, _ = faces.name(people=1)
        self.assertEqual((set(owner[named]), set(owner[strangers])), ({0}, {NOBODY}))
        lo, _, _ = chitra_index.face_links(np.array(faces.vectors), np.array(faces.years), np.array(faces.photos))
        self.assertGreater(np.count_nonzero(np.isin(lo, strangers)), 5 * len(strangers))  # as linked as the family
        self.assertEqual(sum(spread_rows), chitra_index.NAME_ROUNDS * len(named))

    def test_a_name_reaches_as_many_links_as_there_are_rounds(self):
        # A chain of faces, each like the next (0.7) and not the one after it (0.49): a confirmed face's name goes one
        # link a round, so with 6 rounds the 6 faces after it hold some, and the others none.
        chain = Faces()
        chain.add(axis(0), 2022.0)
        for i in range(1, 12):
            chain.add(like(chain.vectors[-1], 0.7, axis(i)), 2022.0 + 0.01 * i)
        with mock.patch.object(chitra_index, "NAME_ROUNDS", 6):
            owner, _ = chain.name(labels=[(0, 0)], people=1)
        self.assertEqual(owner.tolist(), [0] * 7 + [NOBODY] * 5)

    def test_the_worker_leaves_the_other_cores_alone(self):
        # Every thread of numpy's that is there spins between the many small products of the naming (#821).
        script = ("import sys; sys.path.insert(0, sys.argv[1]); import index_worker; import numpy as np\n"
                  "a = np.ones((512, 128), np.float32); b = np.ones((8192, 128), np.float32); a @ b.T\n"
                  "import os; print(os.environ.get('OPENBLAS_NUM_THREADS'))\n"
                  "print(next(line.split()[1] for line in open('/proc/self/status') if line.startswith('Threads:')))")
        env = {k: v for k, v in os.environ.items() if not k.endswith("_NUM_THREADS")}
        setting, threads = subprocess.run([sys.executable, "-B", "-c", script, os.path.dirname(__file__)], env=env,
                                          check=True, capture_output=True, text=True).stdout.split()
        self.assertEqual(setting, "1")  # also where numpy has another BLAS than the worker's own, as in CI
        if "openblas" in np.show_config(mode="dicts")["Build Dependencies"]["blas"].get("name", ""):
            self.assertEqual(int(threads), 1)


# --- links kept from the last naming --------------------------------------------------------------------------


class Library:
    """Photos with faces as the index holds them (float16 vectors) and as naming reads them: live, by (photo, n)."""

    def __init__(self, rng, dim: int = 16, people: int = 6):
        self.rng, self.dim = rng, dim
        self.people = np.array([unit(*v) for v in rng.normal(size=(people, dim))])
        self.photos: dict[int, tuple[float, np.ndarray]] = {}  # photo: year (nan: none), its faces
        self.hidden: set[int] = set()
        self.next = 1

    def faces(self, count: int) -> np.ndarray:
        """Of the people, a little different each time, and now and then of nobody."""
        who = self.rng.integers(-1, len(self.people), count)
        base = np.where(who[:, None] >= 0, self.people[np.maximum(who, 0)], self.rng.normal(size=(count, self.dim)))
        v = base + 0.15 * self.rng.normal(size=(count, self.dim))
        return (v / np.linalg.norm(v, axis=1, keepdims=True)).astype(np.float16)

    def year(self) -> float:
        return float(np.nan if self.rng.random() < 0.05 else 2020 + 3 * self.rng.random())

    def add(self, faces=None, year=None) -> int:
        photo, self.next = self.next, self.next + 1
        self.photos[photo] = (self.year() if year is None else year,
                              self.faces(int(self.rng.integers(1, 4))) if faces is None else faces)
        return photo

    def arrays(self):
        """vec, year, photo, number, sig of the faces of photos neither hidden nor deleted, by (photo, n)."""
        live = sorted(set(self.photos) - self.hidden)
        if not live:
            return np.zeros((0, self.dim), np.float32), *(np.zeros(0, t) for t in (np.float64, np.int64, np.int64)), \
                np.zeros((0, 3), np.int64)
        faces = [self.photos[p][1] for p in live]
        f16 = np.concatenate(faces)
        return (f16.astype(np.float32), np.repeat([self.photos[p][0] for p in live], [len(f) for f in faces]),
                np.repeat(live, [len(f) for f in faces]), np.concatenate([np.arange(len(f)) for f in faces]),
                chitra_index.fingerprints(f16))


def stored(made: str, vec, year, photo, number, sig, links) -> dict:
    """What the next naming reads of these links, through the table as the worker writes it."""
    with contextlib.closing(sqlite3.connect(":memory:")) as db:
        db.execute(chitra_index.LINKS_TABLE)
        chitra_index.store_links(db, made, photo, number, year, sig, *links.found)
        return chitra_index.stored_links(db, made)


def name_with(library: Library, before, people: int, labels, refs):
    """The names and links by a naming that knows `before`, and the rows it worked out."""
    vec, year, photo, number, sig = library.arrays()
    links = chitra_index.Links(vec, year, photo, number, sig, before, keep=True)
    rows = len(links.rows)
    labels = [(f, p) for f, p in labels if f < len(vec)]
    owner, score = chitra_index.name_faces(vec, year, photo, refs, list(range(people)), labels, [], people, links=links)
    return owner, score, links, rows, (vec, year, photo, number, sig)


@unittest.skipUnless(HAS_NUMPY, "naming the faces needs numpy")
class LinksKeptTest(unittest.TestCase):
    """The links of a naming that knows the last one's (Links with `before`) are those worked out from nothing, and so
    are the names, after any change to the faces, their photos or the people."""

    def assertSameLinks(self, kept, fresh, why: str):
        """The same links of each face, in the same order, as alike to the last bit: likenesses are worked out exactly
        where they decide (few_strongest), so pieces of other sizes give the same."""
        for mine, theirs in zip(kept.found, fresh.found):
            self.assertEqual(mine.tolist(), theirs.tolist(), why)

    def check(self, library, before, people, labels, refs, why):
        owner, score, kept, rows, arrays = name_with(library, before, people, labels, refs)
        fresh_owner, fresh_score, fresh, all_rows, _ = name_with(library, None, people, labels, refs)
        self.assertSameLinks(kept, fresh, why)
        self.assertEqual((owner.tolist(), score.tolist()), (fresh_owner.tolist(), fresh_score.tolist()), why)
        return stored("made", *arrays, kept), rows, all_rows

    def test_random_changes_keep_the_links_and_names_of_a_fresh_naming(self):
        changes = ("add", "add", "add several", "copy", "remove", "date", "undate", "hide", "restore", "read again",
                   "read more", "people")
        for seed in range(4):
            rng = np.random.default_rng(seed)
            library = Library(rng)
            for _ in range(60):
                library.add()
            people, labels = 3, [(int(f), int(rng.integers(3))) for f in rng.choice(100, 8, replace=False)]
            refs = library.people[:3] + 0.1 * rng.normal(size=(3, library.dim)).astype(np.float32)
            with mock.patch.object(chitra_index, "LINK_ROWS", 16), mock.patch.object(chitra_index, "LINK_COLUMNS", 40), \
                    mock.patch.object(chitra_index, "LINK_GAINS", seed * 4), mock.patch.object(chitra_index, "LINK_EXACT", 64):
                before, _, _ = self.check(library, None, people, labels, refs, "first")
                worked, out_of = 0, 0
                for step in range(40):
                    change = changes[int(rng.integers(len(changes)))]
                    some = int(rng.choice(sorted(library.photos)))
                    year, faces = library.photos[some]
                    if change == "add":
                        library.add()
                    elif change == "add several":
                        for _ in range(int(rng.integers(2, 12))):
                            library.add()
                    elif change == "copy":  # the same faces in another photo: links as alike as each other
                        library.add(faces.copy(), year)
                    elif change == "remove":
                        del library.photos[some]
                        library.hidden.discard(some)
                    elif change == "date":
                        library.photos[some] = (2020 + 3 * rng.random(), faces)
                    elif change == "undate":
                        library.photos[some] = (np.nan, faces)
                    elif change == "hide":
                        library.hidden.add(some)
                    elif change == "restore" and library.hidden:
                        library.hidden.discard(int(rng.choice(sorted(library.hidden))))
                    elif change == "read again":  # the same photo, other faces as many
                        library.photos[some] = (year, library.faces(len(faces)))
                    elif change == "read more":  # a face more, those it had as they were
                        library.photos[some] = (year, np.concatenate([faces, library.faces(1)]))
                    elif change == "people":
                        labels = [(int(f), int(rng.integers(people))) for f in rng.choice(100, 8, replace=False)]
                        refs = refs + 0.05 * rng.normal(size=refs.shape).astype(np.float32)
                    before, rows, all_rows = self.check(library, before, people, labels, refs, f"{seed} {step} {change}")
                    worked, out_of = worked + rows, out_of + all_rows
                self.assertLess(worked, out_of / 3)  # and it did look at fewer faces

    def scene(self):
        """A family's faces in one year, many more than a list holds, and Ana's photo among them: (library, ana)."""
        library = Library(np.random.default_rng(11), people=2)
        for i in range(40):
            library.add(library.faces(1) if i % 4 else (library.people[i % 2] + 0.0)[None].astype(np.float16),
                        2021 + 0.01 * i)
        ana = library.add(library.people[:1].astype(np.float16), 2021.2)  # like all of the first person's faces
        return library, ana

    def changed(self, change) -> tuple[int, int]:
        """After the first naming of a scene, `change(library, ana)`: the links and names as a fresh naming's (or the
        test fails), and the rows worked out again, of how many."""
        library, ana = self.scene()
        refs = library.people
        before, _, _ = self.check(library, None, 2, [], refs, "first")
        self.assertGreater(np.count_nonzero(before["photo"][before["src"]] == ana), 5)  # Ana's face in many lists
        change(library, ana)
        _, rows, all_rows = self.check(library, before, 2, [], refs, "after")
        return rows, all_rows

    def test_a_face_read_again_has_the_lists_it_was_in_worked_out_again(self):
        # Same photo, same place in it, another vector: the lists that had it are of a face that is no longer.
        def read_again(library, ana):
            library.photos[ana] = (2021.2, library.people[1:2].astype(np.float16))
        rows, all_rows = self.changed(read_again)
        self.assertLess(rows, all_rows)

    def test_a_photo_dated_again_has_the_lists_it_was_in_worked_out_again(self):
        def dated(library, ana):
            library.photos[ana] = (2024.0, library.photos[ana][1])  # years away from the others
        self.changed(dated)

    def test_a_photo_hidden_or_removed_has_the_lists_it_was_in_worked_out_again(self):
        self.changed(lambda library, ana: library.hidden.add(ana))
        self.changed(lambda library, ana: library.photos.pop(ana))

    def test_a_restored_photo_has_its_links_worked_out_again(self):
        library, ana = self.scene()
        before, _, _ = self.check(library, None, 2, [], library.people, "first")
        library.hidden.add(ana)
        before, _, _ = self.check(library, before, 2, [], library.people, "hidden")
        for _ in range(5):  # others like it, while it was hidden
            library.add(library.people[:1].astype(np.float16), 2021.21)
        before, _, _ = self.check(library, before, 2, [], library.people, "more")
        library.hidden.discard(ana)
        self.check(library, before, 2, [], library.people, "restored")

    def test_a_new_face_joins_the_full_lists_it_is_stronger_for(self):
        # Copies of Ana's face: as alike as can be to the faces whose lists hold hers, so each takes them in place of
        # its weakest, and only those after the tenth of the face first in time lose out.
        def copies(library, ana):
            for _ in range(3):
                library.add(library.photos[ana][1].copy(), 2021.2)
        rows, all_rows = self.changed(copies)
        self.assertEqual(rows, 3)  # the new faces alone: nothing was lost

    def test_a_face_read_again_as_its_signs_turned_has_its_links_worked_out_again(self):
        # Two unit vectors as unlike as can be (-1), with the same bits at other places: a fingerprint that weighs each
        # place's bits linearly gave both the same, so the face kept the links of the other.
        one = np.zeros(16, np.float16)
        one[[0, 8]], one[[1, 7]] = 0.5, -0.5
        other = one.copy()
        other[[0, 8]], other[[1, 7]] = -0.5, 0.5  # only those four signs: the zeros stay +0
        self.assertNotEqual(chitra_index.fingerprints(one[None]).tolist(), chitra_index.fingerprints(other[None]).tolist())
        library = Library(np.random.default_rng(13), people=2)
        for i in range(12):
            near = (one if i % 2 else other).astype(np.float32) + 0.05 * library.rng.normal(size=16)
            library.add((near / np.linalg.norm(near))[None].astype(np.float16), 2021 + 0.01 * i)
        ana = library.add(one[None], 2021.05)
        refs = np.array([one, other], np.float32)
        before, _, _ = self.check(library, None, 2, [], refs, "first")
        library.photos[ana] = (2021.05, other[None])
        self.check(library, before, 2, [], refs, "read again")

    def test_near_copies_are_worked_out_exactly_a_bounded_batch_at_a_time(self):
        # Faces a float16 step apart from each other: all within the product's error of each other, so every pair is
        # looked at again exactly; a piece of them once took gigabytes at once.
        rng = np.random.default_rng(14)
        dim, count = 64, 128
        base = unit(*rng.normal(size=dim)).astype(np.float16)
        vec = np.repeat(base[None], count, 0)
        bits = vec.view(np.uint16)
        bits[np.arange(count), np.arange(count) % dim] += (1 + np.arange(count) // dim).astype(np.uint16)
        self.assertEqual(len(np.unique(vec, axis=0)), count)  # no copies: the copy cap leaves them all
        vec = vec.astype(np.float32)
        year, photo = np.full(count, 2021.0), np.arange(count)
        sizes = []
        exact = chitra_index.exact_likeness

        def counted(a, b):
            sizes.append(a.size)
            return exact(a, b)

        with mock.patch.object(chitra_index, "exact_likeness", counted), \
                mock.patch.object(chitra_index, "LINK_EXACT", 64 * dim, create=True):
            batched = chitra_index.face_links(vec, year, photo)
        self.assertGreater(sum(sizes), 20 * count * dim)  # most pairs looked at again
        self.assertLessEqual(max(sizes), 64 * dim)
        with mock.patch.object(chitra_index, "LINK_EXACT", 1 << 40, create=True):
            whole = chitra_index.face_links(vec, year, photo)
        for mine, theirs in zip(batched, whole):
            self.assertEqual(mine.tolist(), theirs.tolist())

    def test_a_naming_without_new_faces_adds_nothing_to_kept_lists(self):
        # A hidden photo: the lists that had it are worked out again, and no new face can join any other.
        library, ana = self.scene()
        before, _, _ = self.check(library, None, 2, [], library.people, "first")
        library.hidden.add(ana)
        calls, pieces = [], []
        few, piece = chitra_index.few_strongest, chitra_index.link_piece
        with mock.patch.object(chitra_index, "few_strongest", lambda *a: calls.append(1) or few(*a)), \
                mock.patch.object(chitra_index, "link_piece", lambda *a: pieces.append(1) or piece(*a)):
            name_with(library, before, 2, [], library.people)
        self.assertGreater(len(pieces), 0)
        self.assertEqual(len(calls), len(pieces))  # the links of the rows, and no gains

    def test_a_change_of_model_works_out_every_link_again(self):
        rng = np.random.default_rng(7)
        library = Library(rng)
        for _ in range(40):
            library.add()
        refs = library.people[:2]
        before, _, _ = self.check(library, None, 2, [], refs, "first")
        for photo, (year, faces) in library.photos.items():  # another model: every vector another
            library.photos[photo] = (year, library.faces(len(faces)))
        _, rows, all_rows = self.check(library, before, 2, [], refs, "another model")
        self.assertEqual(rows, all_rows)


# --- in a build, from the catalog ------------------------------------------------------------------------------

A, B = "face 1 0 0 0", "face 0 1 0 0"


@unittest.skipUnless(HAS_NUMPY, "naming the faces needs numpy")
class NamesInBuildTest(WorkerTest):
    def setUp(self):
        super().setUp()
        patcher = naming()
        patcher.start()
        self.addCleanup(patcher.stop)
        self.library.add_person("ana", "Ana", b"1 1 1 1\n" + A.encode())
        self.library.add_person("bo", "Bo", b"1 1 1 1\n" + B.encode())

    def photo(self, asset: str, *faces: str, year: float = 2020.0) -> None:
        self.library.add(asset, "\n".join(["1 1 0 0", "size 100 100", *faces]).encode(),
                         capture_epoch_ms=int((year - 1970) * YEAR_MS))

    def names(self) -> dict[tuple[str, int], tuple[str, float]]:
        return {(asset, n): (person, round(score, 2)) for asset, n, person, score in self.index(
            "SELECT p.asset_id, f.n, f.person, f.score FROM face_names f JOIN face_photos p ON p.id = f.photo")}

    def confirm(self, asset: str, n: int, person: str, x: float, y: float, not_person: str = "") -> None:
        self.library.sql("INSERT INTO asset_faces VALUES ('icloud', ?, ?, ?, ?, ?, 0.1, ?)", asset, n, person, x, y, not_person)

    def test_faces_are_named_once_and_again_when_what_they_are_named_from_changes(self):
        self.photo("ana", f"{A} @ 10 10")
        self.photo("both", f"{A} @ 10 10", "face 1 2 0 0 @ 60 60")
        self.photo("bo", "face 1 9 0 0 @ 40 40", year=2024.0)
        done = self.build()
        self.assertEqual(self.names(), {("ana", 0): ("ana", 1.0), ("both", 0): ("ana", 1.0), ("both", 1): ("bo", 0.89),
                                        ("bo", 0): ("bo", 0.99)})
        self.assertEqual(done["names"]["named"], 4)
        self.assertEqual(self.status()["faces"]["names_due"], False)
        self.assertIsNone(self.build()["names"])  # nothing changed

        changes = {
            "a name taken away": "UPDATE people SET full_name = '' WHERE person_id = 'bo'",
            "a merge": "UPDATE people SET merge_target = 'ana' WHERE person_id = 'bo'",
            "a reference picture": "INSERT INTO face_crops (source_id, crop_id, person_id, cached) VALUES ('icloud', 'ana-9', 'ana', 1)",
            "a confirmed face": "INSERT INTO asset_faces VALUES ('icloud', 'bo', 0, 'ana', 0.45, 0.45, 0.1, '')",
            "a date": "UPDATE assets SET capture_epoch_ms = 0 WHERE asset_id = 'ana'",
        }
        for change, sql in changes.items():
            with self.subTest(change=change):
                if change == "a reference picture":
                    self.library.write_crop("ana-9", b"1 1 1 1\nface 1 1 0 0")
                self.library.sql(sql)
                # Work for the next build, which the app starts by itself: a new reference picture is looked at first.
                faces = self.status()["faces"]
                self.assertTrue(faces["names_due"] or faces["crops"] > 0, faces)
                self.assertIsNotNone(self.build()["names"])
                self.assertEqual(self.status()["faces"]["names_due"], False)
                self.assertIsNone(self.build()["names"])
        self.assertEqual(self.names()[("bo", 0)], ("ana", 1.0))  # merged, and confirmed as Ana
        self.library.sql("UPDATE people SET full_name = 'Anna' WHERE person_id = 'ana'")
        self.assertEqual(self.status()["faces"]["names_due"], False)  # another spelling changes nobody's faces

    def test_a_confirmed_face_counts_where_the_index_found_one(self):
        self.photo("p", f"{A} @ 10 10", f"{B} @ 60 60")
        self.photo("q", f"{A} @ 10 10")
        before = self.build()
        self.assertEqual(self.names(), {("p", 0): ("ana", 1.0), ("p", 1): ("bo", 1.0), ("q", 0): ("ana", 1.0)})
        self.confirm("q", 0, "bo", 0.5, 0.5)  # nowhere near its face
        self.confirm("gone", 0, "bo", 0.15, 0.15)  # a photo the index doesn't have
        self.confirm("p", 1, "nobody-named", 0.15, 0.15)
        self.assertEqual(self.build()["names"]["confirmed"], 0)
        self.assertEqual(self.names(), {("p", 0): ("ana", 1.0), ("p", 1): ("bo", 1.0), ("q", 0): ("ana", 1.0)})
        # 0.07 from the centre of B's face, counting from the top: iCloud's y from the bottom is turned by the sidecar.
        self.confirm("p", 0, "ana", 0.7, 0.7)
        self.assertEqual(self.build()["names"]["confirmed"], 1)
        # Confirmed, it is the surest: Ana is in a photo once. q's face is linked to the one that isn't Ana now, so
        # it is as sure as a link to a face of hers can be at least, not as like her picture as it is.
        self.assertEqual(self.names(), {("p", 1): ("ana", 1.0), ("q", 0): ("ana", 0.65)})
        self.assertEqual(before["names"]["confirmed"], 0)

    def test_a_correction_keeps_a_face_from_whom_it_is_not(self):
        self.photo("p", f"{A} @ 10 10")
        self.photo("q", f"{A} @ 10 10")
        self.build()
        self.confirm("p", 0, "", 0.15, 0.15, not_person="ana")
        self.build()
        self.assertEqual(self.names(), {("q", 0): ("ana", 0.65)})  # its one link is to a face that isn't hers

    def test_names_of_faces_read_again_are_forgotten_until_the_next_build_names_them(self):
        self.photo("p", f"{A} @ 10 10")
        self.photo("q", f"{B} @ 10 10")
        self.build()
        self.library.sql("UPDATE masters SET thumb_checksum = 'edited' WHERE master_id = 'm-p'")
        self.library.cache_image("edited", "thumb", b"1 1 0 0\nsize 100 100\nface 0 1 0 0 @ 50 50")
        with mock.patch.object(chitra_index, "name_all_faces", return_value=None):  # as a build stopped before it
            self.build()
        self.assertEqual((self.names(), self.status()["faces"]["names_due"]), ({("q", 0): ("bo", 1.0)}, True))
        self.assertEqual(self.index("SELECT COUNT(*) FROM face_names"), [(1,)])  # none of faces that are gone
        self.build()
        self.assertEqual(self.names(), {("p", 0): ("bo", 1.0), ("q", 0): ("bo", 1.0)})
        # Read again from a larger image, the same photo in the same row: another face.
        self.library.cache_image("icloud|q", "display", b"1 1 0 0\nsize 100 100\nface 1 0 0 0 @ 50 50")
        with mock.patch.object(chitra_index, "name_all_faces", return_value=None):
            self.build()
        self.assertEqual((self.names(), self.status()["faces"]["names_due"]), ({("p", 0): ("bo", 1.0)}, True))
        self.build()
        self.assertEqual(self.names(), {("p", 0): ("bo", 1.0), ("q", 0): ("ana", 1.0)})

    def test_a_face_read_again_as_it_was_keeps_its_name(self):
        self.photo("p", f"{A} @ 10 10")
        self.photo("none", "nobody here")
        self.build()
        named = self.names()
        # Larger images of both, which show the same: a photo without faces, and the same face where it was.
        self.library.cache_image("icloud|none", "display", b"1 1 0 0\nsize 100 100\nnobody here either")
        self.library.cache_image("icloud|p", "display", b"1 1 0 0\nsize 100 100\n" + f"{A} @ 10 10".encode())
        self.assertEqual(self.build("--photo", "none", "--photo", "p")["faces"]["read"], 2)
        self.assertEqual((self.names(), self.status()["faces"]["names_due"]), (named, False))
        # Nor does another photo without a face.
        self.photo("none2", "nobody")
        done = self.build()
        self.assertEqual((done["faces"]["read"], done["names"]), (1, None))  # nothing to name again

    def test_names_come_once_fetching_is_done(self):
        self.photo("p", f"{A} @ 10 10")
        self.photo("q", "1 1 0 0")  # no face, until a larger image shows one
        # `chitra index --fetch` builds without naming, then names once the fetching is done.
        self.assertEqual((self.build("--no-names")["names"], self.names()), (None, {}))
        self.assertEqual(self.status()["faces"]["names_due"], True)
        self.build()
        self.assertEqual(self.names(), {("p", 0): ("ana", 1.0)})
        self.library.cache_image("icloud|q", "display", b"1 1 0 0\nsize 100 100\n" + f"{A} @ 10 10".encode())
        self.assertIsNone(self.build("--photo", "q")["names"])
        self.assertEqual(self.status()["faces"]["names_due"], True)
        self.nice.reset_mock()
        code, lines = self.run_worker("name", "--json-progress")
        self.nice.assert_called_once_with(10)  # as a build: the app comes first
        self.assertEqual(code, 0, lines)
        self.assertEqual(lines[-1], {"event": "done", "names": {"named": 2, "confirmed": 0, "seconds": mock.ANY}})
        self.assertEqual(self.names(), {("p", 0): ("ana", 1.0), ("q", 0): ("ana", 1.0)})
        self.assertEqual(self.run_worker("name", "--json-progress")[1], [{"event": "done", "names": None}])

    def test_a_photo_read_again_at_another_size_is_named_again(self):
        # Confirmed faces are placed by their centre in the photo's size: the same faces in a larger image may be others.
        self.photo("p", f"{A} @ 10 10")
        self.build()
        self.library.cache_image("icloud|p", "display", b"1 1 0 0\nsize 200 200\n" + f"{A} @ 10 10".encode())
        self.assertEqual(self.build("--photo", "p")["faces"]["read"], 1)
        self.assertEqual(self.status()["faces"]["names_due"], True)
        self.assertIsNotNone(self.build()["names"])

    def test_hidden_and_deleted_photos_are_named_again(self):
        # Their faces leave the index at the next build, and so do the names that came along them: the app has to
        # know that there is a build to run.
        for asset in ("p", "q", "r"):
            self.photo(asset, f"{A} @ 10 10")
        self.build()
        self.assertEqual(len(self.names()), 3)
        for change, gone in (("is_hidden", "q"), ("is_deleted", "r")):
            with self.subTest(change):
                self.library.sql(f"UPDATE assets SET {change} = 1 WHERE asset_id = ?", gone)
                self.assertEqual(self.status()["faces"]["names_due"], True)
                self.assertIsNotNone(self.build()["names"])
                self.assertNotIn((gone, 0), self.names())
                self.assertEqual(self.status()["faces"]["names_due"], False)
        self.assertEqual(set(self.names()), {("p", 0)})

    def test_a_photo_hidden_while_a_build_runs_gives_no_names(self):
        # Hidden after the build took the hidden photos out of the index, before it names: its faces neither start a
        # name nor take one, as the fingerprint stored with the names says.
        for asset in ("p", "q", "r"):
            self.photo(asset, f"{A} @ 10 10")
        read_faces = chitra_index.read_faces

        def then_hide(*args, **kwargs):
            done = read_faces(*args, **kwargs)
            self.library.sql("UPDATE assets SET is_hidden = 1 WHERE asset_id = 'q'")
            return done

        with mock.patch.object(chitra_index, "read_faces", side_effect=then_hide), \
                mock.patch.object(chitra_index, "name_faces", wraps=chitra_index.name_faces) as name_faces:
            self.assertEqual(self.build()["names"]["named"], 2)
        self.assertEqual(len(name_faces.call_args.args[0]), 2)  # q's face isn't there to start a name either
        self.assertEqual(set(self.names()), {("p", 0), ("r", 0)})
        self.assertEqual(self.status()["faces"]["names_due"], False)  # what was named from is what is stored
        self.build()  # which takes q's faces out of the index
        self.assertEqual(set(self.names()), {("p", 0), ("r", 0)})

    def test_naming_says_how_far_it_is(self):
        for i in range(3):
            self.photo(f"p{i}", f"{A} @ 10 10")
        with mock.patch.object(chitra_index, "LINK_ROWS", 1):
            code, lines = self.run_worker("build", "--json-progress")
        self.assertEqual(code, 0, lines)
        events = [(line["event"], line.get("done")) for line in lines if line.get("stage") == "names"]
        rounds = chitra_index.NAME_ROUNDS
        self.assertEqual(events[0], ("start", None))
        self.assertEqual(lines[[line.get("stage") for line in lines].index("names")]["total"], 3 + rounds)
        self.assertEqual(events[-1], ("progress", 3 + rounds))  # the last always; those between at most twice a second
        self.assertEqual(lines[-1]["event"], "done")

    def test_without_a_picture_or_a_confirmed_face_the_faces_are_not_even_read(self):
        self.library.sql("DELETE FROM face_crops")
        self.photo("p", f"{A} @ 10 10")
        with mock.patch.object(chitra_index, "name_faces", side_effect=AssertionError("named")):
            self.assertEqual(self.build()["names"]["named"], 0)
        self.assertEqual(self.status()["faces"]["names_due"], False)

    def test_a_library_without_faces_names_nothing(self):
        self.photo("p")  # a picture of Ana, but no photo with a face
        self.assertEqual(self.build()["names"]["named"], 0)
        self.assertEqual((self.names(), self.status()["faces"]["names_due"]), ({}, False))

    def linked_rows(self, *argv) -> int:
        """Builds, and says how many faces it worked out the links of."""
        rows = []
        piece = chitra_index.link_piece

        def counted(a, b):
            rows.append(len(a))
            return piece(a, b)

        with mock.patch.object(chitra_index, "LINK_COLUMNS", 4), mock.patch.object(chitra_index, "link_piece", counted):
            self.assertIsNotNone(self.build(*argv)["names"])
        return sum(rows)

    def test_a_build_after_a_new_photo_links_only_its_faces(self):
        for i in range(12):
            self.photo(f"p{i}", f"face 1 {i / 20} 0 0 @ 10 10")
        self.assertEqual(self.linked_rows(), 12 * 3)  # every face, with 4 of the 12 at a time
        self.photo("new", "face 1 0.33 0 0 @ 10 10")
        self.assertEqual(self.linked_rows(), 4)  # the new face, with every other
        self.assertEqual(self.index("SELECT COUNT(*) FROM face_links"), [(1,)])

    def test_links_made_another_way_are_worked_out_again(self):
        for i in range(12):
            self.photo(f"p{i}", f"face 1 {i / 20} 0 0 @ 10 10")
        self.build()
        self.photo("new", "face 1 0.33 0 0 @ 10 10")
        with mock.patch.object(chitra_index, "NAME_LINKS", 5):  # lists of 10 are not lists of 5
            self.assertEqual(self.linked_rows(), 13 * 4)

    def test_links_stored_wrong_are_worked_out_again(self):
        for i in range(12):
            self.photo(f"p{i}", f"face 1 {i / 20} 0 0 @ 10 10")
        self.build()
        named = self.names()
        # Arrays of other lengths, or a link to a face past the end: not as store_links wrote them.
        # Likenesses no naming stores (none, under the bar, past 1) are not either.
        for wrong in ("SET src = substr(src, 5)", "SET sig = x''", "SET dst = CAST(x'ffffff7f' || substr(dst, 5) AS BLOB)",
                      "SET likeness = zeroblob(length(likeness))",
                      "SET likeness = CAST(x'0000c07f' || substr(likeness, 5) AS BLOB)",
                      "SET likeness = CAST(x'0000c03f' || substr(likeness, 5) AS BLOB)"):
            with self.subTest(wrong):
                self.index(f"UPDATE face_links {wrong}")
                self.photo(f"new {wrong}", "face 0 0 1 0 @ 10 10")  # a stranger: the names of the others stay
                self.assertGreaterEqual(self.linked_rows(), 12 * 3)  # every face's again
                self.assertLessEqual(named.items(), self.names().items())

    def test_names_after_any_change_are_those_of_a_fresh_index(self):
        # A library changed at random between builds; after each, a copy of the index without the links of the last
        # naming names its faces from nothing, and the same.
        rng = np.random.default_rng(12)
        people = [A, B, "face 1 1 1 0"]
        assets, edits = [], 0

        def faces() -> list[str]:
            found = []
            for k in range(int(rng.integers(1, 3))):
                base = np.array(people[int(rng.integers(3))].split()[1:], float)
                found.append(f"face {' '.join(f'{v:.2f}' for v in base + 0.2 * rng.normal(size=4))} @ {10 + 30 * k} 10")
            return found

        def year() -> float:
            return 2020 + 2 * float(rng.random())

        for i in range(25):
            assets.append(f"p{i}")
            self.photo(assets[-1], *faces(), year=year())
        self.build()
        for step in range(25):
            change = ("add", "hide", "delete", "restore", "date", "read again", "confirm")[int(rng.integers(7))]
            asset = assets[int(rng.integers(len(assets)))]
            if change == "add":
                assets.append(f"p{len(assets)}")
                self.photo(assets[-1], *faces(), year=year())
            elif change in ("hide", "delete"):
                column = {"hide": "is_hidden", "delete": "is_deleted"}[change]
                self.library.sql(f"UPDATE assets SET {column} = 1 WHERE asset_id = ?", asset)
            elif change == "restore":
                self.library.sql("UPDATE assets SET is_hidden = 0, is_deleted = 0 WHERE asset_id = ?", asset)
            elif change == "date":
                self.library.sql("UPDATE assets SET capture_epoch_ms = ? WHERE asset_id = ?", int((year() - 1970) * YEAR_MS), asset)
            elif change == "read again":
                edits += 1
                self.library.sql("UPDATE masters SET thumb_checksum = ? WHERE master_id = ?", f"edit{edits}", f"m-{asset}")
                self.library.cache_image(f"edit{edits}", "thumb", "\n".join(["1 1 0 0", "size 100 100", *faces()]).encode())
            else:
                self.library.sql("INSERT OR REPLACE INTO asset_faces VALUES ('icloud', ?, 0, ?, 0.15, 0.15, 0.1, '')",
                                 asset, ("ana", "bo")[int(rng.integers(2))])
            self.build()
            fresh = Path(self.library.data.parent / "fresh")
            shutil.rmtree(fresh, ignore_errors=True)
            fresh.mkdir()
            shutil.copy(self.library.data / "catalog.db", fresh)
            with contextlib.closing(sqlite3.connect(self.library.data / "index.db")) as db:
                db.execute("VACUUM INTO ?", (str(fresh / "index.db"),))
            with contextlib.closing(sqlite3.connect(fresh / "index.db")) as db, db:
                db.execute("DELETE FROM face_links")
                db.execute("DELETE FROM meta WHERE key = 'names_inputs'")
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                self.assertEqual(chitra_index.main(["name", "--data-dir", str(fresh), "--cache-dir", str(self.library.cache)],
                                                   self.model, self.ocr, self.faces), 0)
            with contextlib.closing(sqlite3.connect(fresh / "index.db")) as db:
                again = db.execute("SELECT photo, n, person, score FROM face_names ORDER BY photo, n").fetchall()
            self.assertEqual(self.index("SELECT photo, n, person, score FROM face_names ORDER BY photo, n"), again,
                             (step, change))
            self.assertGreater(len(again), 0)

    def test_a_build_of_some_photos_names_nothing(self):
        self.photo("p", f"{A} @ 10 10")
        self.build()
        self.library.sql("UPDATE people SET full_name = '' WHERE person_id = 'ana'")
        self.assertIsNone(self.build("--photo", "p")["names"])
        self.assertEqual(self.status()["faces"]["names_due"], True)

    def test_an_index_from_before_names_gets_them(self):
        self.photo("p", f"{A} @ 10 10")
        self.build()
        with self.subTest("none"):
            self.index("DROP TABLE face_names")
            self.index("DELETE FROM meta WHERE key IN ('names', 'names_inputs')")
            self.assertEqual(self.status()["faces"]["names_due"], True)
            self.assertEqual(self.build()["names"]["named"], 1)
        with self.subTest("of another shape"):
            self.index("DROP TABLE face_names")
            self.index("CREATE TABLE face_names (photo INTEGER, person TEXT)")
            self.assertEqual(self.build()["names"]["named"], 1)
            self.assertEqual(self.names(), {("p", 0): ("ana", 1.0)})
        with self.subTest("of another face model"):
            self.faces.name = "fake-faces-2"
            self.build()
            self.assertEqual(self.index("SELECT value FROM meta WHERE key = 'names'"), [("fake-faces-2",)])


@unittest.skipUnless(HAS_NUMPY, "naming the faces needs numpy")
class OtherSuitesTest(WorkerTest):
    def test_other_suites_build_without_names_whatever_is_installed(self):
        # They test what a build did before names, and what the app reads then: numpy here changes nothing for them.
        self.library.add_person("ana", "Ana", b"1 1 1 1\n" + A.encode())
        self.library.add("p", b"1 1 0 0\nsize 100 100\n" + f"{A} @ 10 10".encode())
        self.assertIsNone(self.build()["names"])
        self.assertEqual(self.index("SELECT COUNT(*) FROM face_names"), [(0,)])


# --- what the app finds: the real binary, reading the names a real worker process stored --------------------------

import test_cli_index as cli  # noqa: E402  (a module: its tests don't run again here)


@unittest.skipUnless(HAS_NUMPY and cli.BINARY, "needs numpy, and CHITRA_BINARY set to the built chitra")
class NamesFoundTest(unittest.TestCase):
    setUp, run_cli, search, ids = cli.CliIndexTest.setUp, cli.CliIndexTest.run_cli, cli.CliIndexTest.search, cli.CliIndexTest.ids
    assertEqual = unittest.TestCase.assertEqual

    def make(self, confirmed: bool) -> None:
        self.env["INDEX_NAMES"] = "1"  # the worker process names the faces
        self.env["CHITRA_INDEX_FACE_MODEL"] = "fake-faces 4 0.46"  # the real threshold, for the stand-in's vectors
        self.library.add_person("ana", "Ana", b"1 1 1 1\n" + A.encode())
        self.library.add_person("bo", "Bo", b"1 1 1 1\n" + B.encode())
        self.library.add_person("bo-later", "", merged_into="bo")  # as Photos makes one when a face is corrected
        for asset, year, faces in (("ana", 2020, [f"{A} @ 10 10"]), ("both", 2020, [f"{A} @ 10 10", f"{B} @ 60 60"]),
                                   ("kid", 2024.5, ["face 2 1 0 0 @ 40 40"]), ("kid2", 2024.6, ["face 0.55 0.45 0.7 0 @ 40 40"]),
                                   ("faint", 2020, ["face 0.44 0 0.898 0 @ 40 40"])):
            self.library.add(asset, "\n".join(["1 1 0 0", "size 100 100", *faces]).encode(), local_day=int(year) * 10000 + 101,
                             capture_epoch_ms=int((year - 1970) * YEAR_MS))
        if confirmed:  # "not Ana: Bo", on the photo of the younger one
            self.library.sql("INSERT INTO asset_faces VALUES ('icloud', 'kid', 0, 'bo-later', 0.45, 0.45, 0.1, 'ana')")
        run = self.run_cli("index", "--json")
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)

    def people(self) -> dict[str, int]:
        run = self.run_cli("people", "--photos", "--json")
        self.assertEqual(run.returncode, 0, run.stderr)
        return {p["name"]: p["photos"] for p in json.loads(run.stdout)["people"]}

    def found(self, name: str, *more: str) -> dict[str, float]:
        return {a["id"]: round(a["person"], 2) for a in self.search("--person", name, *more)["assets"]}

    def test_the_stored_names_are_what_is_found(self):
        self.make(confirmed=True)
        # The younger one's photos go to Bo: one confirmed, the other along a link of 0.69 from it; neither to Ana.
        self.assertEqual(self.found("Bo"), {"kid": 1.0, "kid2": 0.69, "both": 1.0})
        self.assertEqual(self.found("Ana"), {"ana": 1.0, "both": 1.0})
        self.assertEqual(self.ids("--person", "Ana", "--person", "Bo"), ["both"])
        self.assertEqual(self.people(), {"Ana": 2, "Bo": 3})  # as many as a search finds
        # --min-score raises the bar; under the threshold nothing more is named.
        self.assertEqual(self.found("Ana", "--min-score", "0.4"), {"ana": 1.0, "both": 1.0})
        self.assertEqual(self.found("Bo", "--min-score", "0.9"), {"kid": 1.0, "both": 1.0})
        # Merged since the build: still found under the one merged into.
        self.library.sql("UPDATE people SET merge_target = 'ana' WHERE person_id = 'bo'")
        self.assertEqual(self.people(), {"Ana": 4})

    def test_an_index_without_names_answers_as_before(self):
        self.make(confirmed=True)
        named = (self.found("Bo"), self.people())
        with contextlib.closing(sqlite3.connect(self.library.data / "index.db")) as db, db:
            db.execute("DELETE FROM meta WHERE key = 'names'")
        # Today's rule: whose reference picture a face is most like, the confirmed faces unknown.
        self.assertEqual(self.found("Bo"), {"both": 1.0})
        self.assertEqual(self.found("Ana", "--min-score", "0.4"), {"ana": 1.0, "both": 1.0, "kid": 0.89, "kid2": 0.55, "faint": 0.44})
        self.assertEqual(self.people(), {"Ana": 4, "Bo": 1})
        self.assertNotEqual(named, (self.found("Bo"), self.people()))
