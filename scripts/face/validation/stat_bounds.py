#!/usr/bin/env python3
"""Confidence bounds for face-matching error rates that respect how the comparisons are correlated (host only; no image, no model).

Why this module exists
  The first version of docs/FACE_TEST_MEDIA_REQUIREMENTS.md said that N impostor pairs bound the false-match rate at about 3/N ("rule of three"). That treats every impostor
  comparison as an independent trial. They are not:
    * all frame pairs of the SAME two people share those two people (and near-identical frames of one advertisement are close to duplicates);
    * pairs that share ONE person (A,B) and (A,C) are correlated through A: one lookalike or one badly aligned identity produces many false matches together.
  The independent units are the identities. 10 identities with 5 frames each give about 1,100 impostor FACE pairs but only 45 IDENTITY pairs (and at most 5 pairs that share nobody).

Units of independence used here (all reported, none hidden):
  face pairs        N_faces      what the old rule counted: valid only if every comparison were an independent trial (it is not): ANTI-conservative
  identity pairs    n(n-1)/2     every unordered pair of different people: still correlated through shared people: optimistic
  disjoint pairs    floor(n/2)   the largest set of identity pairs that share nobody: conservative
  identity bootstrap             resamples PEOPLE (with replacement) and recomputes the rate: the standard subset-bootstrap for biometric error rates; this is the reported interval

Everything here is statistics on score arrays; a synthetic input yields a statement about the METHOD (see stat_bound_study.py), never about face-recognition accuracy.
"""
import math
import numpy as np


def wilson(k, n, z=1.96):
    if n <= 0: return [float("nan"), float("nan")]
    p = k / n; d = 1 + z * z / n; c = p + z * z / (2 * n); h = z * math.sqrt(p * (1 - p) / n + z * z / (4 * n * n))
    return [max(0.0, (c - h) / d), min(1.0, (c + h) / d)]


def upper_zero(m, conf=0.95):
    """Exact one-sided upper bound on a rate after 0 failures in m independent trials: 1 - (1-conf)^(1/m) (about 3/m)."""
    return 1.0 if m <= 0 else 1.0 - (1.0 - conf) ** (1.0 / m)


def units(n_identities, face_pairs):
    n = int(n_identities)
    return {"identities": n, "face_pairs_naive": int(face_pairs), "identity_pairs": n * (n - 1) // 2, "disjoint_identity_pairs": n // 2}


def zero_failure_bounds(n_identities, face_pairs, conf=0.95):
    """Upper bounds on the false-match rate when NO false match was observed, under each unit of independence."""
    u = units(n_identities, face_pairs)
    return {"units": u,
            "naive_face_pairs (anti-conservative, do not quote)": upper_zero(u["face_pairs_naive"], conf),
            "identity_pairs (optimistic)": upper_zero(u["identity_pairs"], conf),
            "disjoint_identity_pairs (conservative)": upper_zero(u["disjoint_identity_pairs"], conf)}


def identities_needed(target_rate, conf=0.95, basis="identity_pairs"):
    """Smallest number of EVAL identities whose zero-failure bound reaches target_rate (identity-pair or disjoint-pair basis)."""
    m = math.ceil(math.log(1.0 - conf) / math.log(1.0 - target_rate))      # independent units needed
    if basis == "identity_pairs":
        n = 2
        while n * (n - 1) // 2 < m: n += 1
        return n
    return 2 * m


def identification_false_match(fmr, gallery):
    """Probability that a probe has at least one false match in a gallery of `gallery` OTHER people's faces, if matches were independent at pair rate `fmr`.
    This is why a pair-level FMR says little about a 1:N SEARCH: 20,000 faces at FMR 1e-3 give about 20 false matches per query."""
    return 1.0 - (1.0 - fmr) ** gallery


def _pair_arrays(S, ident):
    """Upper-triangle pair lists (indices, genuine flag) of a similarity matrix; same-frame filtering is the caller's job (pass a mask in `keep`)."""
    iu = np.triu_indices(len(ident), 1)
    return iu[0], iu[1]


def identity_bootstrap(scores, genuine, a_ident, b_ident, threshold, B=2000, seed=7, conf=0.95):
    """Subset (identity) bootstrap of FMR and FNMR at a FIXED threshold.

    scores/genuine/a_ident/b_ident: one entry per face pair (different frames). Each bootstrap draw resamples the PEOPLE with replacement (multinomial counts c_i); a genuine pair of person i
    then carries weight c_i and an impostor pair of persons i != j carries weight c_i * c_j (pairs between two copies of the same drawn person are never impostors).
    Returns point estimates, percentile intervals, the design effect (bootstrap variance over the binomial variance of the same number of pairs) and the effective number of independent pairs.
    """
    scores = np.asarray(scores, np.float64); genuine = np.asarray(genuine, bool)
    ids = sorted(set(a_ident) | set(b_ident)); pos = {x: k for k, x in enumerate(ids)}
    ai = np.array([pos[x] for x in a_ident]); bi = np.array([pos[x] for x in b_ident]); n = len(ids)
    hit = scores >= threshold
    imp = ~genuine
    rng = np.random.default_rng(seed)
    fm, fn = [], []
    for _ in range(B):
        c = rng.multinomial(n, np.full(n, 1.0 / n)).astype(np.float64)
        w_imp = c[ai] * c[bi]; w_gen = c[ai]                      # (genuine pairs have ai == bi)
        wi = w_imp[imp]; wg = w_gen[genuine]
        if wi.sum() > 0: fm.append(float((wi * hit[imp]).sum() / wi.sum()))
        if wg.sum() > 0: fn.append(float((wg * (~hit[genuine])).sum() / wg.sum()))
    lo, hi = (1 - conf) / 2 * 100, (1 + conf) / 2 * 100
    n_imp = int(imp.sum()); n_gen = int(genuine.sum()); k_imp = int((hit & imp).sum()); k_gen = int((~hit & genuine).sum())
    p = k_imp / n_imp if n_imp else float("nan")
    var_b = float(np.var(fm)) if fm else float("nan")
    var_binom = p * (1 - p) / n_imp if n_imp and 0 < p < 1 else float("nan")
    deff = var_b / var_binom if var_binom and var_binom > 0 else float("nan")
    out = {"false_match_rate": p, "false_matches": k_imp, "impostor_face_pairs": n_imp, "fmr_ci95_naive_wilson (ignores correlation)": wilson(k_imp, n_imp),
           "fmr_ci95_identity_bootstrap": [float(np.percentile(fm, lo)), float(np.percentile(fm, hi))] if fm else [float("nan")] * 2,
           "missed_match_rate": k_gen / n_gen if n_gen else float("nan"), "missed_matches": k_gen, "genuine_face_pairs": n_gen,
           "fnmr_ci95_naive_wilson (ignores correlation)": wilson(k_gen, n_gen), "fnmr_ci95_identity_bootstrap": [float(np.percentile(fn, lo)), float(np.percentile(fn, hi))] if fn else [float("nan")] * 2,
           "design_effect_fmr": deff, "effective_independent_impostor_pairs": (n_imp / deff) if deff and deff > 0 and not math.isnan(deff) else float("nan"), "identities": n, "bootstrap_draws": B}
    if k_imp == 0: out["zero_failure_upper_bounds"] = zero_failure_bounds(n, n_imp, conf)
    return out
