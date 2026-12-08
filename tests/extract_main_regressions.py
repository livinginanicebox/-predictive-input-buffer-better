#!/usr/bin/env python3
"""Build a standalone control-flow fixture from verbatim production functions.

No SDK/game code is emulated: the template supplies deterministic players,
collisions, clocks and input sinks. Extracting, rather than copying, the functions
makes these tests fail when the actual input/forecast paths regress.
"""
import pathlib
import re
import sys
import textwrap

root = pathlib.Path(__file__).resolve().parent.parent
source = (root / "src/main.cpp").read_text(encoding="utf-8")
template = (root / "tests/fixtures/main_runtime_test.cpp.in").read_text(encoding="utf-8")
# Skip comments/ordinary strings while counting braces (including lambda bodies).
tokens = re.compile(r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'|[{}]', re.S)


def extract(signature, declaration=False):
    assert source.count(signature) == 1, f"Missing/ambiguous production signature: {signature}"
    start = source.index(signature)
    brace = source.index("{", start)
    depth = 0
    for match in tokens.finditer(source, brace):
        token = match.group()
        if token == "{":
            depth += 1
        elif token == "}":
            depth -= 1
            if depth == 0:
                end = match.end()
                if declaration:
                    end = source.index(";", end) + 1
                return textwrap.dedent(source[start:end])
    raise AssertionError(f"Unterminated production body: {signature}")


blocks = {
    "QUEUED_INPUT": extract("    struct QueuedInput {", True),
    "REPLAY_GUIDE": extract("    struct ReplayGuide {", True),
    "GUIDE_PREDICTION": extract("    struct GuidePrediction {", True),
    "MANUAL_PREDICTION": extract("    struct ManualRoutePrediction {", True),
}
blocks["MOTION_FORECAST_STATE"] = "\n".join([
    extract("    struct MotionForecastState {", True),
    "MotionForecastState motionForecast;",
    extract("    struct MotionForecastScope {", True),
])
functions = [
    "    void resetPending() {",
    "    double replayFrame(PlayLayer* layer) {",
    "    bool hasGuidedQueue() {",
    "    void stopReplayGuide(PlayLayer* layer, std::string reason, bool log, bool synchronize) {",
    "    void resetReplayGuideAttempt(PlayLayer* layer) {",
    "    bool replayGuideContext(PlayLayer* layer) {",
    "    void observeReplayGuide(PlayLayer* layer) {",
    "    void pressGhost(PlayerObject* ghost, bool down) {",
    "    void releaseAutoClicks() {",
    "    int simulate(PlayLayer* layer, PlayerObject* p1, PlayerObject* p2, bool dual, int delay, bool down, int horizon, int releaseAfter,\n",
    "    double clickMs() {",
    "    bool sameCrash(int k, int ret, int base, int& streak) {",
    "    int searchSmallest(int horizon, int maxDelay, int base, int* landed, std::function<int(int, int, SimEnd*)> const& score,\n",
    "    std::optional<bool> interceptReplayGuide(PlayLayer* layer, PlayerObject* p1, PlayerObject* p2, bool dual,\n",
    "    void queueInput(int ticks, bool down) {",
    "    std::optional<bool> interceptCorrection(PlayLayer* layer, PlayerObject* p1, PlayerObject* p2, bool dual,\n",
    "    void manualRouteChanged() {",
    "    std::optional<bool> interceptManualRoute(PlayLayer* layer, PlayerObject* p1, PlayerObject* p2, bool dual,\n",
    "    void tryAutoRelease(PlayLayer* layer, PlayerObject* p1) {",
    "    bool touchingTargetOrb(PlayerObject* player, GameObject* target) {",
    "    bool staysInTargetOrb(PlayerObject* player, GameObject* target, float stepFraction) {",
    "    void deliverPending(PlayLayer* layer, PlayerObject* player) {",
]
blocks["PRODUCTION_FUNCTIONS"] = "\n\n".join([
    extract("    enum class SimEnd {", True),
    extract("    struct PortalSafetyGuard {", True),
    *(extract(signature) for signature in functions),
])
# The guide must run before local safe-platform/orb shortcuts or release/rhythm
# heuristics. These wiring assertions complement the compiled runtime fixtures.
intercept = extract("    bool intercept(GJBaseGameLayer* self, bool down, bool isPlayer1) {")
assert intercept.index("interceptReplayGuide(") < intercept.index("prediction_policy::passOrbPress(")
assert intercept.index("interceptReplayGuide(") < intercept.index("rescueQueuedTurn(")
assert intercept.index("interceptReplayGuide(") < intercept.index("interceptCorrection(")
assert intercept.index("interceptCorrection(") < intercept.index("interceptManualRoute(")
assert intercept.index("interceptManualRoute(") < intercept.index("prediction_policy::passOrbPress(")
assert intercept.index("interceptManualRoute(") < intercept.index("rescueQueuedTurn(")
assert intercept.index("interceptManualRoute(") < intercept.index("MotionForecastScope ordinaryMotion(true)")
assert intercept.index("MotionForecastScope ordinaryMotion(true)") < intercept.index("alignOrb(")
assert 'motionForecast.limited ? "BUFFERED" : "SAVED"' in intercept
assert "motion estimate reaches" in intercept
assert "forecast stopped: {}" in intercept
assert "motionEstimateNote()" in intercept
for name in ("interceptReplayGuide", "interceptManualRoute", "tryAutoRelease"):
    body = next(extract(signature) for signature in functions if f"{name}(" in signature)
    assert "MotionForecastScope strictMotion;" in body
assert "bool previouslyHeld = buf.realInput;" in intercept
assert intercept.index("bool previouslyHeld = buf.realInput;") < intercept.index("buf.realInput = down;")
assert "buf.releaseShift" not in intercept[intercept.index("if (!buf.queue.empty() && anyWave"):], "A delivered tap must not blindly shift a later physical release"
assert "rollGap" not in intercept, "A landing must not suppress searching a known-dying route"
for name, value in blocks.items():
    assert template.count(f"@{name}@") == 1
    template = template.replace(f"@{name}@", value)
output = pathlib.Path(sys.argv[1])
output.parent.mkdir(parents=True, exist_ok=True)
output.write_text(template, encoding="utf-8")
