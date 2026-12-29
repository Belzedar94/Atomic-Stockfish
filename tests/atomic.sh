#!/usr/bin/env bash
# Verify the Atomic-only UCI contract and record the normative Atomic perft suite.
#
# Usage:
#   tests/atomic.sh --protocol-only [path/to/engine]
#   tests/atomic.sh --perft [path/to/engine]
#   ATOMIC_PERFT_NET=/path/to/net tests/atomic.sh --perft [path/to/engine]
#
# The protocol-only gate is expected to pass before the Atomic rules port. The
# perft gate is intentionally strict and will fail until those rules are wired
# into Position and move generation.

set -u

MODE="${1:---protocol-only}"
if [[ "$MODE" == "--protocol-only" || "$MODE" == "--perft" ]]; then
    shift
else
    echo "usage: $0 [--protocol-only|--perft] [path/to/engine]" >&2
    exit 2
fi

ENGINE="${1:-./atomic-stockfish}"
PERFT_NET="${ATOMIC_PERFT_NET:-}"

if [[ ! -x "$ENGINE" ]]; then
    echo "Atomic test engine is not executable: $ENGINE" >&2
    exit 2
fi
if [[ -n "$PERFT_NET" && ! -f "$PERFT_NET" ]]; then
    echo "Atomic perft NNUE file does not exist: $PERFT_NET" >&2
    exit 2
fi

fail() {
    echo "Atomic test failed: $*" >&2
    exit 1
}

protocol_output="$({
    printf 'uci\n'
    printf 'setoption name UCI_Variant value atomic\n'
    printf 'isready\n'
    printf 'quit\n'
} | "$ENGINE")"

grep -Eq '^id name Atomic-Stockfish( |$)' <<<"$protocol_output" \
    || fail "missing Atomic-Stockfish UCI identity"
grep -Fxq 'id author the Atomic-Stockfish developers (see AUTHORS file)' <<<"$protocol_output" \
    || fail "Atomic-Stockfish attribution changed"
grep -Fxq 'option name UCI_Variant type combo default atomic var atomic' <<<"$protocol_output" \
    || fail "UCI_Variant must be a single-value atomic combo"
[[ "$(grep -Ec '^option name UCI_Variant ' <<<"$protocol_output")" -eq 1 ]] \
    || fail "UCI_Variant must be advertised exactly once"
if grep -Eq '^option name (UCI_Elo|UCI_ShowWDL|UCI_LimitStrength)' <<<"$protocol_output"; then
    fail "orthodox Elo and WDL options must not be exposed"
fi
grep -Fxq 'option name SyzygyProbeLimit type spin default 6 min 0 max 6' <<<"$protocol_output" \
    || fail "Atomic Syzygy must be exposed with a six-piece limit"
grep -Fxq 'uciok' <<<"$protocol_output" || fail "missing uciok"
grep -Fxq 'readyok' <<<"$protocol_output" || fail "missing readyok"

# The advertised option list is a closed world, not a list of things that merely
# have to be present. Every check above answers "is X still there?", which is
# why a build that quietly grew thirteen extra search options went unnoticed for
# nineteen commits until a user read the list. Compare the whole set instead.
options_fixture="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/fixtures/uci_options.txt"
[[ -f "$options_fixture" ]] || fail "missing UCI option fixture: $options_fixture"

advertised_options="$(grep '^option name ' <<<"$protocol_output" \
    | sed -e 's/^option name //' -e 's/ type .*$//' | tr -d '\r' | LC_ALL=C sort)"
expected_options="$(tr -d '\r' <"$options_fixture" | grep -v '^$' | LC_ALL=C sort)"
if [[ "$advertised_options" != "$expected_options" ]]; then
    echo "Atomic test failed: advertised UCI options do not match tests/fixtures/uci_options.txt" >&2
    echo "  '<' = recorded but missing, '>' = advertised but not recorded" >&2
    diff <(printf '%s\n' "$expected_options") <(printf '%s\n' "$advertised_options") >&2 || true
    exit 1
fi

# A tuning build (`make tune=yes`) also dumps the SPSA input block on stdout
# before uciok, which is how this leak became visible in the first place. A
# release build must never do that.
if grep -Eq '^[A-Za-z_][A-Za-z0-9_]*,-?[0-9]+,-?[0-9]+,-?[0-9]+,' <<<"$protocol_output"; then
    fail "engine printed an SPSA parameter block; this build must not define ATOMIC_TUNE_SEARCH"
fi

# The engine evaluates with NNUE only. With a network, `eval` must stop at the
# Atomic terminal instead of entering an orthodox two-king evaluator. Without
# one, it must report the missing network rather than evaluate anything.
terminal_eval_output="$({
    if [[ -n "$PERFT_NET" ]]; then
        printf 'setoption name EvalFile value %s\n' "$PERFT_NET"
    else
        printf 'setoption name EvalFile value missing-uci-eval-contract-test.nnue\n'
    fi
    printf 'position fen 8/8/8/8/8/8/8/K7 b - - 0 1\n'
    printf 'eval\n'
    printf 'isready\n'
    printf 'quit\n'
} | "$ENGINE")"
if [[ -n "$PERFT_NET" ]]; then
    grep -Fq 'Final evaluation: none (Atomic terminal)' <<<"$terminal_eval_output" \
        || fail "terminal eval must not enter an orthodox two-king evaluator"
else
    grep -Fq 'network is not available' <<<"$terminal_eval_output" \
        || fail "eval without a network must report the missing network"
    if grep -Fq 'Final evaluation' <<<"$terminal_eval_output"; then
        fail "eval without a network must not print an evaluation"
    fi
fi
grep -Fxq 'readyok' <<<"$terminal_eval_output" \
    || fail "engine did not remain responsive after terminal eval"

# `hashmates` lists the replies that the hash knows to be a mate. A new hash knows none.
hashmates_output="$(printf 'position startpos\nhashmates\nisready\nquit\n' | "$ENGINE")"
grep -Fxq 'hashmates' <<<"$hashmates_output" \
    || fail "hashmates on an empty hash must list nothing"

# Perft is a rules diagnostic and must not depend on evaluation. In particular,
# the default Use NNUE=true mode and a network that failed to load must neither
# reject the command nor turn a valid result into zero.
networkless_perft_output="$({
    printf 'uci\n'
    printf 'setoption name EvalFile value missing-uci-perft-contract-test.nnue\n'
    printf 'position startpos\n'
    printf 'go perft 1\n'
    printf 'isready\n'
    printf 'quit\n'
} | "$ENGINE")"
grep -Fxq 'Nodes searched: 20' <<<"$networkless_perft_output" \
    || fail "UCI perft must work when the requested NNUE is unavailable"
grep -Fxq 'readyok' <<<"$networkless_perft_output" \
    || fail "engine did not remain responsive after networkless UCI perft"

echo "Atomic UCI protocol contract passed"

if [[ "$MODE" == "--protocol-only" ]]; then
    exit 0
fi

# variant|chess960|position|depth|expected nodes
PERFT_CASES=(
    'atomic|false|startpos|4|197326'
    'atomic|false|fen rn2kb1r/1pp1p2p/p2q1pp1/3P4/2P3b1/4PN2/PP3PPP/R2QKB1R b KQkq - 0 1|4|1434825'
    'atomic|false|fen rn1qkb1r/p5pp/2p5/3p4/N3P3/5P2/PPP4P/R1BQK3 w Qkq - 0 1|4|714499'
    'atomic|false|fen r4b1r/2kb1N2/p2Bpnp1/8/2Pp3p/1P1PPP2/P5PP/R3K2R b KQ - 0 1|2|148'
    'atomic|true|fen 8/8/8/8/8/8/2k5/rR4KR w KQ - 0 1|4|61401'
    'atomic|true|fen r3k1rR/5K2/8/8/8/8/8/8 b kq - 0 1|4|98729'
    'atomic|true|fen Rr2k1rR/3K4/3p4/8/8/8/7P/8 w kq - 0 1|4|241478'
    'atomic|true|fen 1R4kr/4K3/8/8/8/8/8/8 b k - 0 1|4|17915'
)

# `go perft` bypasses evaluation, so the default NNUE mode needs no network.
PERFT_MODES=(true)
if [[ -n "$PERFT_NET" ]]; then
    PERFT_MODES=(true pure)

    # `go perft` deliberately bypasses evaluation, so node counts alone cannot
    # prove that the requested network was accepted. Authenticate the fixture
    # once with a real search before exercising both perft modes.
    nnue_probe_output="$({
        printf 'uci\n'
        printf 'setoption name EvalFile value %s\n' "$PERFT_NET"
        printf 'setoption name Use NNUE value true\n'
        printf 'isready\n'
        printf 'position startpos\n'
        printf 'go nodes 1\n'
        printf 'quit\n'
    } | "$ENGINE")"
    grep -Eq 'NNUE evaluation using (Legacy Atomic V1|AtomicNNUEV2)' <<<"$nnue_probe_output" \
        || fail "perft fixture was not authenticated as a supported Atomic NNUE backend"
    grep -Eq '^bestmove [a-h][1-8][a-h][1-8][nbrq]?$' <<<"$nnue_probe_output" \
        || fail "Atomic NNUE perft preflight did not complete a search"
fi

perft_failed=0
for eval_mode in "${PERFT_MODES[@]}"; do
    for case_data in "${PERFT_CASES[@]}"; do
        IFS='|' read -r variant chess960 position depth expected <<<"$case_data"

        output="$({
            printf 'uci\n'
            printf 'setoption name UCI_Variant value %s\n' "$variant"
            if [[ -n "$PERFT_NET" ]]; then
                printf 'setoption name EvalFile value %s\n' "$PERFT_NET"
            fi
            printf 'setoption name Use NNUE value %s\n' "$eval_mode"
            printf 'setoption name UCI_Chess960 value %s\n' "$chess960"
            printf 'isready\n'
            printf 'position %s\n' "$position"
            printf 'go perft %s\n' "$depth"
            printf 'quit\n'
        } | "$ENGINE")"

        if grep -Fxq "Nodes searched: $expected" <<<"$output"; then
            printf 'PASS perft mode=%s depth=%s expected=%s chess960=%s\n' \
                "$eval_mode" "$depth" "$expected" "$chess960"
        else
            printf 'FAIL perft mode=%s depth=%s expected=%s chess960=%s\n' \
                "$eval_mode" "$depth" "$expected" "$chess960" >&2
            perft_failed=1
        fi
    done
done

if [[ "$perft_failed" -ne 0 ]]; then
    fail "one or more normative Atomic perft cases did not match"
fi

echo "Atomic perft contract passed"
