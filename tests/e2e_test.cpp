/*
 * SPDX-FileCopyrightText: 2026 fcitx5-skk-mozc contributors
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Real end-to-end test:
 *   real fcitx5 Instance → real skk.so addon → real libskk → real mozc_server
 *
 * Uses fcitx5's TestFrontend (libtestfrontend.so) to:
 *   - create an InputContext as if a real application connected,
 *   - send synthesised key events through the actual addon dispatch chain,
 *   - declare expected committed strings ahead of time via
 *     pushCommitExpectation, which the framework asserts as commits arrive.
 *
 * This reproduces the *real* bugs we hit — yomi extraction in ▽ / ▼ mode,
 * carry-over after ESC, double-commit on multi-bunsetsu Enter — by driving
 * the same code path the user does, just with synthetic input.
 *
 * Pre-requisite at run time: a reachable mozc_server (the same one fcitx5
 * normally uses). The test binary inherits the env var
 * SKK_MOZC_MOZC_SERVER from the test runner.
 */

#include <fcitx-utils/key.h>
#include <fcitx-utils/standardpaths.h>
#include <fcitx-utils/testing.h>
#include <fcitx/addonmanager.h>
#include <fcitx/candidatelist.h>
#include <fcitx/inputcontext.h>
#include <fcitx/inputcontextmanager.h>
#include <fcitx/inputmethodmanager.h>
#include <fcitx/inputmethodgroup.h>
#include <fcitx/inputpanel.h>
#include <fcitx/instance.h>
#include <fcitx-module/testfrontend/testfrontend_public.h>

#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <vector>

using namespace fcitx;

namespace {

// Send a sequence of single-char key events through the test frontend.
// String chars map to fcitx5 Key() syntax: lowercase letters as-is, uppercase
// produce a Shift+letter event, and a few control names ('Return', 'space',
// 'BackSpace', 'Escape') are recognised by Key's constructor.
void sendKeys(AddonInstance *testfrontend, ICUUID uuid,
              const std::vector<std::string> &keys) {
    for (const auto &k : keys) {
        testfrontend->call<ITestFrontend::keyEvent>(uuid, Key(k), false);
        testfrontend->call<ITestFrontend::keyEvent>(uuid, Key(k), true);
    }
}

std::optional<std::string> focusedCandidateText(InputContext *ic) {
    auto *raw = ic->inputPanel().candidateList().get();
    auto *list = dynamic_cast<CommonCandidateList *>(raw);
    if (!list) return std::nullopt;
    int idx = list->globalCursorIndex();
    if (idx < 0 || idx >= list->totalSize()) return std::nullopt;
    return list->candidateFromAll(idx).text().toString();
}

} // namespace

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;

    // addonPaths / dataPaths are *relative* to testBinaryDir; the nix
    // derivation places skk.so + libtestfrontend.so under
    //   $out/share/skk-mozc/e2e/addons/
    // and the addon / inputmethod confs under
    //   $out/share/skk-mozc/e2e/data/addon|inputmethod
    // System fcitx5 dirs are still searched too via StandardPaths so e.g.
    // testui's runtime asset lookups don't break.
    setupTestingEnvironment(TESTING_BINARY_DIR,
                            {"addons"},
                            {"data"});
    if (const char *e = std::getenv("SKK_MOZC_E2E_CONFIG_DIR")) {
        setenv("FCITX_CONFIG_DIR", e, 1);
    }
    if (const char *e = std::getenv("FCITX_ADDON_DIRS")) {
        std::fprintf(stderr, "[DEBUG] FCITX_ADDON_DIRS=%s\n", e);
    }
    if (const char *e = std::getenv("FCITX_DATA_DIRS")) {
        std::fprintf(stderr, "[DEBUG] FCITX_DATA_DIRS=%s\n", e);
    }

    char arg0[] = "skk-mozc-e2e-test";
    char arg1[] = "--disable=all";
    char arg2[] = "--enable=testfrontend,testui,skk";
    char *iargv[] = {arg0, arg1, arg2};
    Instance instance(3, iargv);
    instance.addonManager().registerDefaultLoader(nullptr);
    instance.addonManager().load();

    auto *testfrontend =
        instance.addonManager().addon("testfrontend", /*load=*/true);
    if (!testfrontend) {
        std::fprintf(stderr,
                     "[FAIL] could not load testfrontend addon\n");
        return 2;
    }

    // skk IM is registered later, inside the dispatcher, once the addon
    // manager has fully initialised and the skk addon has registered its
    // input method with InputMethodManager.

    int failures = 0;

    instance.eventDispatcher().schedule(
        [&instance, testfrontend, &failures]() {
            // Install skk into the default input method group now that the
            // addon manager has loaded the skk addon (which registered its
            // IM with the InputMethodManager).
            auto group = instance.inputMethodManager().currentGroup();
            group.inputMethodList().clear();
            group.inputMethodList().push_back(
                InputMethodGroupItem("keyboard-us"));
            group.inputMethodList().push_back(InputMethodGroupItem("skk"));
            group.setDefaultInputMethod("skk");
            instance.inputMethodManager().setGroup(std::move(group));

            auto uuid =
                testfrontend->call<ITestFrontend::createInputContext>("e2e");
            auto *ic = instance.inputContextManager().findByUUID(uuid);
            ic->focusIn();
            instance.setCurrentInputMethod(ic, "skk", true);

            // === Scenario 1: simple compound noun ===
            // Typing "Asahishinbunn" + SPACE + Enter should commit
            // "朝日新聞" exactly once.
            testfrontend->call<ITestFrontend::pushCommitExpectation>(
                "朝日新聞");
            sendKeys(testfrontend, uuid,
                     {"A", "s", "a", "h", "i", "s", "h", "i", "n",
                      "b", "u", "n", "n", "space", "Return"});

            // === Partial commit: split あさひしんぶん into あさひ / しんぶん.
            // Selecting 朝日 must immediately open candidates for しんぶん.
            for (bool ui_select : {false, true}) {
                sendKeys(testfrontend, uuid,
                         {"A", "s", "a", "h", "i", "s", "h", "i", "n",
                          "b", "u", "n", "n", "space", "Shift+Left",
                          "Shift+Left", "Shift+Left", "Shift+Left"});
                for (int i = 0; i < 40 && focusedCandidateText(ic) != "朝日"; ++i) {
                    sendKeys(testfrontend, uuid, {"space"});
                }
                if (focusedCandidateText(ic) != "朝日") {
                    std::fprintf(stderr, "[FAIL] partial commit: no 朝日 candidate\n");
                    ++failures;
                } else {
                    testfrontend->call<ITestFrontend::pushCommitExpectation>("朝日");
                    if (ui_select) {
                        // Exercise CandidateWord::select directly, as a UI
                        // click does without going through key dispatch.
                        auto list = std::dynamic_pointer_cast<CommonCandidateList>(
                            ic->inputPanel().candidateList());
                        list->candidate(list->cursorIndex()).select(ic);
                    } else {
                        sendKeys(testfrontend, uuid, {"Return"});
                    }
                    if (focusedCandidateText(ic) != "新聞" ||
                        ic->inputPanel().clientPreedit().toString() != "新聞") {
                        std::fprintf(stderr, "[FAIL] partial commit: no 新聞 continuation\n");
                        ++failures;
                    } else {
                        testfrontend->call<ITestFrontend::pushCommitExpectation>("新聞");
                        sendKeys(testfrontend, uuid, {"Return"});
                    }
                }
                sendKeys(testfrontend, uuid, {"Escape"});
            }

            // Mozc's content key for 最初から may omit から, but its
            // converted segment consumes さいしょから, not just さいしょ.
            sendKeys(testfrontend, uuid,
                     {"S", "a", "i", "s", "y", "o", "k", "a", "r", "a",
                      "m", "o", "n", "d", "a", "i", "space"});
            for (int i = 0; i < 40 && focusedCandidateText(ic) != "最初から"; ++i) {
                sendKeys(testfrontend, uuid, {"space"});
            }
            if (focusedCandidateText(ic) != "最初から") {
                std::fprintf(stderr, "[FAIL] partial commit: no 最初から candidate\n");
                ++failures;
            } else {
                testfrontend->call<ITestFrontend::pushCommitExpectation>("最初から");
                sendKeys(testfrontend, uuid, {"Return"});
                if (focusedCandidateText(ic) != "問題") {
                    std::fprintf(stderr, "[FAIL] partial commit: expected only もんだい after 最初から\n");
                    ++failures;
                } else {
                    testfrontend->call<ITestFrontend::pushCommitExpectation>("問題");
                    sendKeys(testfrontend, uuid, {"Return"});
                }
            }
            sendKeys(testfrontend, uuid, {"Escape"});

            // === Scenario 2: the user-reported multi-bunsetsu
            //     "Yakinikuteisyokugatabetainaa SPC ENTER" regression ===
            // Old buggy code committed two strings (the refiner's
            // segment-by-segment guess + the panel's full sentence);
            // pushCommitExpectation enforces exactly one.
            testfrontend->call<ITestFrontend::pushCommitExpectation>(
                "焼肉定食が食べたいなあ");
            sendKeys(testfrontend, uuid,
                     {"Y", "a", "k", "i", "n", "i", "k", "u",
                      "t", "e", "i", "s", "y", "o", "k", "u",
                      "g", "a", "t", "a", "b", "e", "t", "a",
                      "i", "n", "a", "a", "space", "Return"});

            // Note on bare-modifier handling: real Wayland/X11 fires a
            // standalone Shift_L (keysym 0xffe1) press immediately before
            // a Shift+letter chord. classifyPanelKey now maps that bare
            // modifier to PanelKey::ModifierOnly → PanelAction::Ignore so
            // the mozc panel stays open until the real letter arrives.
            // The fix is exercised by panel_dispatch_test's
            // "ModifierOnly … → Ignore" cases — we can't reproduce it via
            // TestFrontend here because fcitx5's default IM switch key in
            // the test environment is bare Shift, which swallows the
            // event before skk sees it.

            // === Scenario 2'': EXACT user input "oKane<space>Kasegu" ===
            // Lowercase 'o' commits 'お' as plain hiragana (NOT a ▽).
            // Capital K starts ▽, ane fills ▽かね (only 2 chars).
            // Then SPACE opens mozc panel for "かね" — and capital K to
            // start "Kasegu" must CommitAndForward, not SoftAbort.
            sendKeys(testfrontend, uuid, {"Escape"});
            testfrontend->call<ITestFrontend::pushCommitExpectation>("お");
            testfrontend->call<ITestFrontend::pushCommitExpectation>("金");
            testfrontend->call<ITestFrontend::pushCommitExpectation>("かせぐ");
            sendKeys(testfrontend, uuid,
                     {"o", "K", "a", "n", "e", "space",
                      "K", "a", "s", "e", "g", "u", "Return"});
            sendKeys(testfrontend, uuid, {"Escape"});

            // === Scenario 2': "Okane<space>Kasegu<Enter>" multi-word ===
            //
            // User-reported regression: typing this whole sequence used to
            // commit "せぐか", which happens when the mozc panel SoftAborts
            // the capital K instead of CommitAndForward'ing — libskk then
            // tries to interpret K as okurigana for ▽おかね, fails the
            // dict lookup, enters register mode, and Return commits the
            // register buffer (せぐ) + okurigana (か).
            //
            // Correct behaviour with CommitAndForward (current code):
            //   ▽おかね + SPACE → mozc panel
            //   K     → CommitAndForward: commit "お金", reset libskk,
            //           libskk receives K and starts a fresh ▽K.
            //   asegu → ▽かせぐ (lowercase g is plain romaji)
            //   Enter → libskk commits "かせぐ" as kana (no conversion).
            //
            // Two commits in order: "お金" then "かせぐ".
            sendKeys(testfrontend, uuid, {"Escape"});
            testfrontend->call<ITestFrontend::pushCommitExpectation>("お金");
            testfrontend->call<ITestFrontend::pushCommitExpectation>("かせぐ");
            sendKeys(testfrontend, uuid,
                     {"O", "k", "a", "n", "e", "space",
                      "K", "a", "s", "e", "g", "u", "Return"});
            sendKeys(testfrontend, uuid, {"Escape"});

            // === Scenario 3: ESC abandons in-progress conversion ===
            // After ESC there must be no leftover ▽yomi. Re-typing a new
            // word and committing it should produce ONLY the new word,
            // not concatenated with the abandoned one.
            sendKeys(testfrontend, uuid,
                     {"A", "s", "a", "h", "i", "space", "Escape"});
            testfrontend->call<ITestFrontend::pushCommitExpectation>(
                "大丈夫");
            sendKeys(testfrontend, uuid,
                     {"D", "a", "i", "j", "y", "o", "u", "b", "u",
                      "space", "Return"});

            // === Scenario 4: navigate past the last candidate ===
            // (a) Short yomi (small candidate count, all fit in one page):
            //     spam Space past the last to hit the within-page boundary.
            // (b) Longer yomi (many candidates → multiple pages): spam
            //     Space across page boundaries — this is the path that
            //     historically tripped fcitx5's invalid-index assertion.
            // No commit expectation: PASS means we survived the spam.
            sendKeys(testfrontend, uuid,
                     {"A", "s", "a", "h", "i", "space"});
            for (int i = 0; i < 50; ++i) {
                testfrontend->call<ITestFrontend::keyEvent>(
                    uuid, Key("space"), false);
                testfrontend->call<ITestFrontend::keyEvent>(
                    uuid, Key("space"), true);
            }
            sendKeys(testfrontend, uuid, {"Escape"});

            sendKeys(testfrontend, uuid,
                     {"K", "a", "n", "j", "i", "space"});
            for (int i = 0; i < 200; ++i) {
                testfrontend->call<ITestFrontend::keyEvent>(
                    uuid, Key("space"), false);
                testfrontend->call<ITestFrontend::keyEvent>(
                    uuid, Key("space"), true);
            }
            sendKeys(testfrontend, uuid, {"Escape"});

            // (c) Explicit Page_Down / Page_Up spam — this is the *other*
            //     historical route into a cursor / currentPage_ desync,
            //     because CommonCandidateList::next() advances the page
            //     without moving the cursor. We re-anchor the cursor in
            //     mozc_integration; this scenario locks that contract in.
            sendKeys(testfrontend, uuid,
                     {"K", "a", "n", "j", "i", "space"});
            for (int i = 0; i < 100; ++i) {
                testfrontend->call<ITestFrontend::keyEvent>(
                    uuid, Key("Page_Down"), false);
                testfrontend->call<ITestFrontend::keyEvent>(
                    uuid, Key("Page_Down"), true);
            }
            for (int i = 0; i < 100; ++i) {
                testfrontend->call<ITestFrontend::keyEvent>(
                    uuid, Key("Page_Up"), false);
                testfrontend->call<ITestFrontend::keyEvent>(
                    uuid, Key("Page_Up"), true);
            }
            sendKeys(testfrontend, uuid, {"Escape"});

            // === Scenario 5: REGRESSION — at cursor=totalSize-1, typing
            //     a non-Space printable character must still CommitAndForward
            //     the focused (last) candidate the same way it does at any
            //     middle cursor.
            //
            // User report (2026-06-07): "一番下ではない選択肢であれば、
            // その候補で確定する前に、次の文字を打ちはじめたら、自動で
            // 確定してくれるのだが、一番下の候補のときは、そのようには
            // ならず、変な挙動になる". I.e. CommitAndForward works at
            // middle cursors but breaks at cursor == totalSize - 1.
            //
            // (a) MIDDLE-cursor control case: SPC opens panel, no further
            //     navigation (cursor=0), then 'a' commits cand 0 + libskk
            //     turns 'a' into 'あ' and commits that.
            sendKeys(testfrontend, uuid, {"Escape"});
            sendKeys(testfrontend, uuid,
                     {"A", "s", "a", "h", "i", "space"});
            auto middle_candidate = focusedCandidateText(ic);
            if (!middle_candidate) {
                std::fprintf(stderr,
                             "[FAIL] scenario 5a: no focused candidate\n");
                ++failures;
            } else {
                testfrontend->call<ITestFrontend::pushCommitExpectation>(
                    *middle_candidate);
            }
            testfrontend->call<ITestFrontend::pushCommitExpectation>("あ");
            sendKeys(testfrontend, uuid, {"a"});
            sendKeys(testfrontend, uuid, {"Escape"});

            // (b) BOTTOM-cursor case: spam SPC so the cursor stops at
            //     totalSize-1 (NextCandidate caps there), then type 'a'.
            //     Expectation: SAME behaviour as the middle case — commit
            //     of the focused (= last) candidate, then 'あ' from 'a'.
            //     If the user-reported "変な挙動" reproduces here the
            //     pushCommitExpectation queue will fail.
            //
            sendKeys(testfrontend, uuid, {"Escape"});
            sendKeys(testfrontend, uuid, {"A", "s", "a", "h", "i", "space"});
            for (int i = 0; i < 200; ++i) {
                testfrontend->call<ITestFrontend::keyEvent>(
                    uuid, Key("space"), false);
                testfrontend->call<ITestFrontend::keyEvent>(
                    uuid, Key("space"), true);
            }
            auto bottom_candidate = focusedCandidateText(ic);
            if (!bottom_candidate) {
                std::fprintf(stderr,
                             "[FAIL] scenario 5b: no focused candidate\n");
                ++failures;
            } else {
                testfrontend->call<ITestFrontend::pushCommitExpectation>(
                    *bottom_candidate);
            }
            testfrontend->call<ITestFrontend::pushCommitExpectation>("あ");
            testfrontend->call<ITestFrontend::keyEvent>(
                uuid, Key("a"), false);
            testfrontend->call<ITestFrontend::keyEvent>(
                uuid, Key("a"), true);
            sendKeys(testfrontend, uuid, {"Escape"});

            instance.exit();
        });

    // Note: instance.exec() returns false when instance.exit() is called
    // explicitly, which is the normal happy path for our test. The
    // testfrontend's pushCommitExpectation throws/aborts on a mismatch so
    // reaching the bottom of the dispatcher schedule already implies the
    // expected commits arrived in order. We treat exec()'s return as
    // informational only.
    instance.exec();

    std::printf("e2e test: %s\n", failures == 0 ? "PASS" : "FAIL");
    return failures == 0 ? 0 : 1;
}
