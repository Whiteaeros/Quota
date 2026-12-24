# Copyright (C) 2026 Kaleb Rounsevel
# SPDX-License-Identifier: GPL-3.0-or-later

"""Register of one-way thread-claim latches, and what each does across a save switch.

The save-switch blocker (f6f3f9c, and the harness in test_save_switch_seam.py)
was one instance of a class: a thread id claimed once with
`InterlockedCompareExchange(&x, id, 0)` and never cleared goes stale the moment
the game replaces that thread, and loading a second save is exactly that event.

This file is the register. It is a source-level audit, deliberately separable
from the seam harness so either can be removed without touching the other.
"""

import pathlib
import re
import unittest


ROOT = pathlib.Path(__file__).resolve().parent


class LoadSeamThreadLatchRegisterTest(unittest.TestCase):
    """The generalisation of the save-switch blocker.

    g_renderThreadId was not special.  Any `InterlockedCompareExchange(&x, id, 0)`
    that latches a thread id and is never cleared goes stale the moment the game
    replaces that thread - which is exactly what a save load does.  The renderer's
    latch is now cleared at the load-state seam; this test enumerates every other
    latch of that shape so a new one cannot appear silently, and records what each
    known one does across a save switch.

    A failure here means a claim-style latch was added, removed, or moved.  That
    is not automatically a bug - but somebody has to decide, and this is where the
    decision gets written down.
    """

    CLAIM = re.compile(r"InterlockedCompareExchange\(&(\w+),\s*([A-Za-z_]\w*),\s*0\)")

    # file -> latch -> what happens to it across a save switch.
    REGISTER = {
        # FIXED (f6f3f9c) and covered by SaveSwitchSeamTest above.
        ("stats_render.cpp", "g_renderThreadId"):
            "cleared by StatsRenderResetHistory at the verified load-state seam",
        # KNOWN STALE, reported, deliberately not fixed here.
        #
        # This is the SAME one-way latch on the collector's dispatch hook, and it
        # is never cleared anywhere - not at a load, not at the seam, only zeroed
        # when the DLL loads.  If the game replaces its simulation thread across a
        # save load the way it replaces the UI thread, h_BuildingDispatch takes the
        # mismatch early-return forever and NO lane collects anything at all.  That
        # is strictly worse than the render-latch bug: the panels would then be
        # empty because there is no data, not because the draw was refused.
        # Evidence to check first: the THREAD health line reports thread_mismatches
        # and last_mismatch_thread; a nonzero mismatch count after a save switch
        # confirms it bites.  Changing collector thread-ownership semantics is not
        # this test's call to make.
        ("stats.cpp", "g_expectedThread"):
            "KNOWN STALE - never cleared; would silence the whole collector if the "
            "game replaces its dispatch thread across a load",
        # KNOWN STALE, low impact.  WaterPanelProbe keeps its own private copy of
        # the same latch and never clears it either.  The probe draws nothing and
        # writes nothing, so a stale owner costs diagnostics only: the water probe
        # goes permanently silent after the first save switch.
        ("water_probe.cpp", "g_renderThreadId"):
            "KNOWN STALE - read-only probe; goes silent after a save switch",
        # Not a thread latch: one-shot language resolution, process-scoped, and a
        # save switch cannot change the resolved language.
        ("stats_localization.cpp", "g_resolvedLanguage"):
            "not a thread latch; process-scoped one-shot",
    }

    def test_no_unregistered_claim_style_latch_exists(self):
        found = {}
        for source in sorted(list(ROOT.glob("*.cpp")) + list(ROOT.glob("*.h"))):
            if source.name.startswith("save_switch_seam"):
                continue  # the harness itself is not shipped code
            text = source.read_text(encoding="utf-8", errors="replace")
            for latch, _ in self.CLAIM.findall(text):
                found[(source.name, latch)] = True
        self.assertEqual(
            set(self.REGISTER), set(found),
            "a claim-style one-way latch was added, removed or moved. Every one of "
            "these goes stale when the game replaces the thread that claimed it, "
            "which is what loading a second save does. Decide what the new one does "
            "across a save switch and record it in REGISTER.",
        )

    def test_the_renderer_latch_is_still_cleared_at_the_load_state_seam(self):
        renderer = (ROOT / "stats_render.cpp").read_text(encoding="utf-8")
        reset = renderer[renderer.index("void StatsRenderResetHistory"):]
        reset = reset[: reset.index("\n}\n")]
        self.assertIn("InterlockedExchange(&g_renderThreadId, 0);", reset)
        # ...and only at that seam. A clear anywhere else would turn the latch into
        # "last thread wins" and stop it guarding an active save at all.
        self.assertEqual(
            2, renderer.count("InterlockedExchange(&g_renderThreadId, 0);"),
            "g_renderThreadId must be cleared in exactly two places: "
            "StatsRenderInit (plugin startup) and StatsRenderResetHistory (the "
            "load-state seam).",
        )

if __name__ == "__main__":
    unittest.main()
