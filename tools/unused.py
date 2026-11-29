"""Candidates for dead code in Hydra's own sources (read-only, prints a list).

A name that looks like a function or member (followed by '(' somewhere) and that occurs only in one header/source
pair, at most twice (declaration + definition), is probably never called. Also lists names occurring exactly once.
Heuristic: virtual overrides called by JUCE, callbacks passed by name and macros show up as false positives.

    python -I tools/unused.py [--all]
"""
import os, re, sys, collections

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DIRS = ["src", "tests", "tools", "plugin"]
EXT = (".h", ".cpp", ".mm")
JUCE_OVERRIDES = set("""paint resized mouseDown mouseUp mouseDrag mouseMove mouseEnter mouseExit mouseWheelMove
mouseDoubleClick keyPressed timerCallback handleAsyncUpdate run changeListenerCallback buttonClicked
sliderValueChanged comboBoxChanged audioDeviceIOCallbackWithContext audioDeviceAboutToStart audioDeviceStopped
audioDeviceError handleIncomingMidiMessage prepareToPlay releaseResources processBlock createEditor hasEditor
getName acceptsMidi producesMidi getTailLengthSeconds getNumPrograms getCurrentProgram setCurrentProgram
getProgramName changeProgramName getStateInformation setStateInformation isBusesLayoutSupported initialise
shutdown systemRequestedQuit anotherInstanceStarted getApplicationName getApplicationVersion
moreThanOneInstanceAllowed closeButtonPressed focusGained focusLost visibilityChanged parentHierarchyChanged
lookAndFeelChanged colourChanged textEditorTextChanged textEditorReturnKeyPressed textEditorEscapeKeyPressed
textEditorFocusLost hitTest getTooltip filesDropped isInterestedInFileDrag itemDropped isInterestedInDragSource
itemDragEnter itemDragExit itemDragMove paintOverChildren childrenChanged moved broughtToFront
userTriedToCloseWindow minimisationStateChanged activeWindowStatusChanged scrollBarMoved
listBoxItemClicked paintListBoxItem getNumRows selectedRowsChanged returnKeyPressed deleteKeyPressed
modifierKeysChanged inputAttemptWhenModal enablementChanged getMouseCursor drawTooltip
QueryInterface AddRef Release main WinMain DllMain DllGetClassObject DllCanUnloadNow""".split())
KEYWORDS = set("""if for while switch return sizeof alignof decltype static_assert catch new delete operator
noexcept defined throw case do else""".split())

tok = re.compile(r"[A-Za-z_]\w*")
call = re.compile(r"\b([A-Za-z_]\w*)\s*\(")
strip = re.compile(r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\])*"', re.S)

counts = collections.Counter()
where = collections.defaultdict(set)
perfile = collections.defaultdict(collections.Counter)
defs = set()   # names seen once in a definition-like spot (not after '.', '->' or '::' of a call)
callish = set()
for d in DIRS:
    for base, _, files in os.walk(os.path.join(ROOT, d)):
        for f in files:
            if not f.endswith(EXT):
                continue
            path = os.path.join(base, f)
            text = open(path, encoding="utf-8", errors="replace").read()
            code = strip.sub(" ", text)
            stem = os.path.relpath(os.path.splitext(path)[0], ROOT).replace("\\", "/")
            for m in tok.finditer(code):
                counts[m.group(0)] += 1
                where[m.group(0)].add(stem)
                perfile[m.group(0)][os.path.basename(path)] += 1
                before = code[max(0, m.start() - 2):m.start()]
                if not (before.endswith(".") or before.endswith("->")):
                    defs.add((m.group(0), path))
            for m in call.finditer(code):
                callish.add(m.group(1))

# The web app and the Android app call into C++ only through strings; nothing to add there.
rows = []
for name in callish:
    if name in KEYWORDS or name in JUCE_OVERRIDES or len(name) < 3 or name.isupper():
        continue
    n = counts[name]
    files = perfile[name]
    if len(where[name]) != 1:
        continue
    stem = next(iter(where[name]))
    # declared in X.h and defined in X.cpp, nothing else: never called
    pair = n == 2 and len(files) == 2 and all(v == 1 for v in files.values())
    # occurs once, not as a member call on something: a definition nobody calls
    single = n == 1 and any(d[0] == name for d in defs)
    if pair or single:
        rows.append((stem, name, n))

for stem, name, n in sorted(rows):
    print(f"{stem:45s} {name:40s} {n}")
print(f"\n{len(rows)} candidates", file=sys.stderr)
