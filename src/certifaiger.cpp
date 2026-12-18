#include <algorithm>
#include <array>
#include <cassert>
#include <cctype>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <limits>
#include <optional>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "aiger.h"
namespace {

constexpr unsigned INVALID_LIT = std::numeric_limits<unsigned>::max();
constexpr unsigned circuits{2}; // W, M
constexpr unsigned times{3};    // t0, t1, t2
aiger *model, *witness, *check;
std::array<aiger *, circuits> aig;
unsigned next_lit{2};
struct predicates {
  unsigned R{1}, RK{1}, F{1}, FK{1}, C{1}, P{1};
};

// Inputs, latches, and AND gates are numbered consecutively, and every AND
// gate only uses smaller literals. The encoding below relies on this order.
bool reencoded(const aiger *circuit) {
  unsigned l{};
  for (unsigned i = 0; i < circuit->num_inputs; ++i)
    if (circuit->inputs[i].lit != 2 * (++l)) return false;
  for (unsigned i = 0; i < circuit->num_latches; ++i)
    if (circuit->latches[i].lit != 2 * (++l)) return false;
  for (unsigned i = 0; i < circuit->num_ands; ++i) {
    const aiger_and *a = circuit->ands + i;
    if (a->lhs != 2 * (++l) || a->rhs0 >= a->lhs || a->rhs1 >= a->lhs)
      return false;
  }
  return l == circuit->maxvar;
}

// Parse command-line arguments, initialize aigs
const char *initialize(int argc, char *argv[]) {
  if (argc > 1 && !std::strcmp(argv[1], "--version"))
    std::cout << VERSION << "\n", exit(0);
  if (argc < 3)
    std::cerr << "Usage: " << argv[0] << " model witness [check=check.aig]\n",
        exit(1);
  // for the rest of the logic witness comes before model
  const char *paths[3] = {argv[2], argv[1], argc > 3 ? argv[3] : "check.aig"};
  check = aiger_init();
  aig = {witness = aiger_init(), model = aiger_init()};
  for (unsigned c = 0; c < circuits; ++c) {
    if (const char *err = aiger_open_and_read_from_file(aig[c], paths[c]))
      std::cerr << "Error reading " << (c ? "model '" : "witness '") << paths[c]
                << "': " << err << '\n',
          exit(1);

    if (!reencoded(aig[c]))
      std::cerr << "Error: " << (c ? "model '" : "witness '") << paths[c]
                << "' is not reencoded\n",
          exit(1);
  }
  std::cout << "Certify Model Checking Witnesses in AIGER\n";
  std::cout << VERSION << " " << GITID << "\n";

  return paths[2];
}

void finalize(const char *path) {
  if (!aiger_open_and_write_to_file(check, path))
    std::cerr << "Error writing " << path << "\n", exit(1);
  aiger_reset(check);
  aiger_reset(witness);
  aiger_reset(model);
}

// Check reset stratification of unmapped witness latches using Kahn.
// Mapped latches are leaves: their reset equations are checked by Reset.
bool stratified(
    const aiger *circuit,
    const std::vector<std::pair<unsigned, unsigned>> &shared) {
  const unsigned n = circuit->maxvar + 1;
  std::vector<bool> mapped(n);
  for (const auto &[w, m] : shared) mapped.at(aiger_lit2var(w)) = true;
  std::vector<unsigned> in_degree(n);
  std::vector<unsigned> stack;
  stack.reserve(n);
  for (unsigned i = 0; i < circuit->num_ands; ++i) {
    aiger_and *a = circuit->ands + i;
    in_degree[aiger_lit2var(a->rhs0)]++;
    in_degree[aiger_lit2var(a->rhs1)]++;
  }
  for (unsigned i = 0; i < circuit->num_latches; ++i) {
    aiger_symbol *l = circuit->latches + i;
    if (!mapped[aiger_lit2var(l->lit)] && l->reset != l->lit)
      in_degree[aiger_lit2var(l->reset)]++;
  }
  for (unsigned i = 0; i < n; ++i)
    if (!in_degree[i]) stack.push_back(i);
  unsigned visited{};
  while (!stack.empty()) {
    unsigned l{aiger_var2lit(stack.back())};
    stack.pop_back();
    visited++;
    if (aiger_and *a = aiger_is_and(circuit, l)) {
      unsigned s = aiger_lit2var(a->rhs0);
      unsigned t = aiger_lit2var(a->rhs1);
      if (!--in_degree[s]) stack.push_back(s);
      if (!--in_degree[t]) stack.push_back(t);
    } else if (aiger_symbol *lat = aiger_is_latch(circuit, l)) {
      unsigned r = aiger_lit2var(lat->reset);
      if (!mapped[aiger_lit2var(l)] && lat->reset != lat->lit &&
          !--in_degree[r])
        stack.push_back(r);
    }
  }
  return visited == n;
}

unsigned conj(unsigned s, unsigned t) {
  assert(next_lit % 2 == 0);
  aiger_add_and(check, next_lit, s, t);
  unsigned ret{next_lit};
  next_lit += 2;
  return ret;
}
template <typename... Rest>
unsigned conj(unsigned s, unsigned t, unsigned u, Rest... rest) {
  return conj(conj(s, t), u, rest...);
}
template <typename... Rest>
unsigned disj(unsigned s, unsigned t, Rest... rest) {
  return aiger_not(conj(aiger_not(s), aiger_not(t), aiger_not(rest)...));
}
unsigned imply(unsigned s, unsigned t) {
  return aiger_not(conj(s, aiger_not(t)));
}
unsigned equivalent(unsigned s, unsigned t) {
  return conj(imply(s, t), imply(t, s));
}

std::optional<std::pair<unsigned, std::string_view>>
parse_num(std::string_view c, const char *msg) {
  const auto start = c.find_first_not_of(" \f\n\r\t\v");
  if (start == std::string_view::npos) return std::nullopt;
  c = c.substr(start);
  unsigned value{};
  auto [end, err] = std::from_chars(c.data(), c.data() + c.size(), value);
  if (err != std::errc()) {
    std::cerr << "Ignoring invalid " << msg << c << "\n";
    return std::nullopt;
  }
  const auto offset = static_cast<std::string_view::size_type>(end - c.data());
  return std::pair{value, c.substr(offset)};
}

bool read_mapping_comment(std::vector<std::pair<unsigned, unsigned>> &mapping,
                          std::string_view keyword) {
  assert(mapping.empty());
  if (!witness->comments) return false;
  const char *const *p = witness->comments;
  bool found{};
  unsigned num_mapped{};
  for (const char *c; (c = *p++);) {
    std::string_view line{c};
    if (!line.starts_with(keyword)) continue;
    found = true;
    auto parsed_num =
        parse_num(line.substr(keyword.size()),
                  "mapping comment missing number of mapped literals: ");
    if (!parsed_num) return false;
    num_mapped = parsed_num->first;
    break;
  }
  if (!found) return false;
  std::cout << "Found " << keyword << "comment for " << num_mapped
            << " literals\n";
  mapping.reserve(num_mapped);
  for (unsigned i = 0; i < num_mapped; ++i) {
    const char *c = *p++;
    if (!c) {
      std::cerr << "Ignoring incomplete mapping" << num_mapped << " lines\n";
      return false;
    }
    auto witness_lit = parse_num(c, "mapping due to witness literal");
    if (!witness_lit) return false;
    auto model_lit =
        parse_num(witness_lit->second, "mapping due to model literal");
    if (!model_lit) return false;
    mapping.emplace_back(witness_lit->first, model_lit->first);
  }
  return true;
}

bool read_mapping_symbols(std::vector<std::pair<unsigned, unsigned>> &mapping,
                          const char symbol) {
  assert(mapping.empty());
  bool found{};
  mapping.reserve(witness->num_inputs + witness->num_latches);
  for (unsigned i = 0; i < witness->num_inputs + witness->num_latches; ++i) {
    unsigned s = 2 * (i + 1);
    bool mapped{};
    const char *c = aiger_get_symbol(witness, s);
    if (!c) continue;
    std::string_view name{c};
    const auto pos = name.find(symbol);
    mapped = pos != std::string_view::npos;
    if (!mapped) continue;
    auto literal = parse_num(name.substr(pos + 1), "mapping in symbol table");
    if (!literal) continue;
    found = true;
    mapping.emplace_back(s, literal->first);
  }
  if (!found) return false;
  std::cout << "Found symbol table mapping " << symbol << " for "
            << mapping.size() << " literals\n";
  return true;
}

// There are three ways to get a mapping indicating the shared literals
// and interventions: 1) A MAPPING comment 2) Symbol table 3) Default mapping
std::array<std::vector<std::pair<unsigned, unsigned>>, 2> read_mapping() {
  std::vector<std::pair<unsigned, unsigned>> shared, interventions;
  std::cout << "Reading shared literal mapping\n";
  if (!read_mapping_comment(shared, "MAPPING ") &&
      !read_mapping_symbols(shared, '=')) {
    std::cout << "No shared literals mapping found, using default\n";
    const unsigned mapped_inputs =
        std::min(model->num_inputs, witness->num_inputs);
    const unsigned mapped_latches =
        std::min(model->num_latches, witness->num_latches);
    shared.reserve(mapped_inputs + mapped_latches);
    for (unsigned i = 0; i < mapped_inputs; ++i)
      shared.emplace_back(witness->inputs[i].lit, model->inputs[i].lit);
    for (unsigned i = 0; i < mapped_latches; ++i)
      shared.emplace_back(witness->latches[i].lit, model->latches[i].lit);
  }

  std::cout << "Reading transition literal mapping\n";
  if (!read_mapping_comment(interventions, "INTERVENTION ") &&
      !read_mapping_symbols(interventions, '<')) {
    std::cout << "No intervention mapping found, using default\n";
    interventions.reserve(model->num_latches);
    for (unsigned i = 0; i < witness->num_latches; ++i) {
      aiger_symbol *l = witness->latches + i;
      if (aiger_is_constant(l->next)) continue;
      interventions.emplace_back(l->lit, l->next);
    }
  }

  return {shared, interventions};
}

// Shared literals are substituted into the model, so each model input or latch
// must stay a free variable in the checks: it has to be mapped to its own
// witness input or latch. Constants, gates, or a witness variable shared by
// several model literals would restrict the model states considered, while
// Reset and Transition constrain model latches only in their antecedents.
bool valid_shared(const std::vector<std::pair<unsigned, unsigned>> &shared) {
  std::vector<bool> used(witness->maxvar + 1);
  for (auto [w, m] : shared) {
    if (w > 2 * witness->maxvar + 1 || m > 2 * model->maxvar + 1) {
      std::cerr << "Mapping " << w << " " << m << " out of range\n";
      return false;
    }
    if (aiger_is_constant(w) ||
        (!aiger_is_input(witness, w) && !aiger_is_latch(witness, w))) {
      std::cerr << "Mapping " << w << " " << m
                << " is not from a witness input or latch\n";
      return false;
    }
    if (aiger_is_constant(m) ||
        (!aiger_is_input(model, m) && !aiger_is_latch(model, m))) {
      std::cerr << "Mapping " << w << " " << m
                << " is not to a model input or latch\n";
      return false;
    }
    if (used[aiger_lit2var(w)]) {
      std::cerr << "Mapping " << w << " " << m
                << " reuses a witness input or latch\n";
      return false;
    }
    used[aiger_lit2var(w)] = true;
  }
  return true;
}

// Create three copies of the merged witness and model circuits with latches
// turned to inputs. The witness has the lower indices as it is often a
// superset of the model.
// Returns map[circuit][time]
std::array<std::array<std::vector<unsigned>, times>, circuits>
unroll(const std::vector<std::pair<unsigned, unsigned>> &shared) {
  const std::array<unsigned, circuits> size = {2 * (witness->maxvar + 1),
                                               2 * (model->maxvar + 1)};
  std::array<std::array<std::vector<unsigned>, times>, circuits> map;

  for (unsigned c = 0; c < circuits; ++c) {
    for (unsigned t = 0; t < times; ++t) {
      map[c][t].assign(size[c], INVALID_LIT);
      map[c][t][0] = 0;
      map[c][t][1] = 1;
    }
  }

  for (unsigned t = 0; t < times; ++t) {
    for (unsigned c = 0; c < circuits; ++c) {
      if (c) { // map the shared latches already in the witness
        for (auto [w, m] : shared) {
          map[c][t][m] = map[0][t][w];
          map[c][t][aiger_not(m)] = map[0][t][aiger_not(w)];
        }
      }

      for (unsigned l = 0; l < size[c]; l += 2) {
        assert(next_lit % 2 == 0);
        if (map[c][t][l] != INVALID_LIT) continue;
        if (aiger_is_input(aig[c], l) || aiger_is_latch(aig[c], l))
          aiger_add_input(check, next_lit, nullptr);
        else if (aiger_and *a = aiger_is_and(aig[c], l)) {
          assert(map[c][t][a->rhs0] != INVALID_LIT);
          assert(map[c][t][a->rhs1] != INVALID_LIT);
          aiger_add_and(check, next_lit, map[c][t][a->rhs0],
                        map[c][t][a->rhs1]);
        } else
          std::abort();
        map[c][t][l] = next_lit++;
        map[c][t][l + 1] = next_lit++;
      }
    }
  }

  return map;
}

// Encodes the predicates for model and witness at each time step of the
// unrolling into the check circuit.
// Returns predicates[circuit][time]{R, RK, F, FK, C, P}
std::array<std::array<predicates, times>, circuits> encode_predicates(
    const std::array<std::array<std::vector<unsigned>, times>, circuits> &map,
    const std::vector<std::pair<unsigned, unsigned>> &shared) {
  std::array<std::array<predicates, times>, circuits> predicates;
  std::array<std::vector<aiger_symbol *>, circuits> K;
  K[0].reserve(shared.size());
  K[1].reserve(shared.size());
  for (auto [w, m] : shared) {
    if (auto *l = aiger_is_latch(witness, w)) K[0].push_back(l);
    if (auto *l = aiger_is_latch(model, m)) K[1].push_back(l);
  }

  for (unsigned c = 0; c < circuits; ++c) {
    for (unsigned t = 0; t < times; ++t) {

      for (auto l : K[c])
        predicates[c][t].RK =
            conj(predicates[c][t].RK,
                 equivalent(map[c][t][l->lit], map[c][t][l->reset]));
      for (unsigned i = 0; i < aig[c]->num_latches; ++i) {
        aiger_symbol *l = aig[c]->latches + i;
        predicates[c][t].R =
            conj(predicates[c][t].R,
                 equivalent(map[c][t][l->lit], map[c][t][l->reset]));
      }

      if (t < times - 1) { // no transitions at last time step
        for (auto l : K[c])
          predicates[c][t].FK =
              conj(predicates[c][t].FK,
                   equivalent(map[c][t][l->next], map[c][t + 1][l->lit]));
        for (unsigned i = 0; i < aig[c]->num_latches; ++i) {
          aiger_symbol *l = aig[c]->latches + i;
          predicates[c][t].F =
              conj(predicates[c][t].F,
                   equivalent(map[c][t][l->next], map[c][t + 1][l->lit]));
        }
      }

      for (unsigned i = 0; i < aig[c]->num_constraints; ++i)
        predicates[c][t].C =
            conj(predicates[c][t].C, map[c][t][aig[c]->constraints[i].lit]);

      for (unsigned i = 0; i < aig[c]->num_bad; ++i)
        predicates[c][t].P =
            conj(predicates[c][t].P, aiger_not(map[c][t][aig[c]->bad[i].lit]));
      // if neither outputs nor justice is defined assume old aiger
      if (!aig[c]->num_bad && !aig[c]->num_justice)
        for (unsigned i = 0; i < aig[c]->num_outputs; ++i)
          predicates[c][t].P = conj(
              predicates[c][t].P, aiger_not(map[c][t][aig[c]->outputs[i].lit]));
    }
  }

  return predicates;
}

unsigned fairness_size() {
  return std::max(model->num_fairness, witness->num_fairness);
}

unsigned justice_size(unsigned i) {
  const unsigned witness_size =
      i < witness->num_justice ? witness->justice[i].size : 0u;
  return std::max(model->justice[i].size, witness_size);
}

// Keep the model group count and pad corresponding signal lists to their maximum.
// Missing negated signals are false in the model and true in the witness.
std::vector<unsigned> flatten_Q(const aiger *circuit,
                                const std::vector<unsigned> &map) {
  std::vector<unsigned> lits;
  unsigned size = fairness_size();
  for (unsigned i = 0; i < model->num_justice; i++)
    size += justice_size(i);
  lits.reserve(size);
  for (unsigned i = 0; i < fairness_size(); i++) {
    unsigned q = circuit == model ? 0u : 1u;
    if (i < circuit->num_fairness) q = aiger_not(map[circuit->fairness[i].lit]);
    lits.push_back(q);
  }
  for (unsigned i = 0; i < model->num_justice; i++) {
    for (unsigned j = 0; j < justice_size(i); j++) {
      unsigned q = circuit == model ? 0u : 1u;
      if (i < circuit->num_justice && j < circuit->justice[i].size)
        q = aiger_not(map[circuit->justice[i].lits[j]]);
      lits.push_back(q);
    }
  }
  assert(lits.size() == size);
  return lits;
}

// Reconstruct Q using the same padded shape as flatten_Q.
unsigned disjoin_Q(const std::vector<unsigned> &lits) {
  unsigned predicate{1}, fair{0};
  unsigned pos{0};
  for (unsigned i = 0; i < fairness_size(); i++)
    fair = disj(fair, lits.at(pos++));
  for (unsigned i = 0; i < model->num_justice; i++) {
    unsigned rank{fair};
    for (unsigned j = 0; j < justice_size(i); j++)
      rank = disj(rank, lits.at(pos++));
    predicate = conj(predicate, rank);
  }
  assert(pos == lits.size());
  return predicate;
}

// Encodes the witness rank at time `current` with interventions
// replaced by their corresponding values from time `next`.
std::pair<unsigned, std::vector<unsigned>>
intervene(const std::vector<std::pair<unsigned, unsigned>> &interventions,
          const std::vector<unsigned> &current,
          const std::vector<unsigned> &next) {
  std::vector<unsigned> intervention_map(2 * (witness->maxvar + 1),
                                         INVALID_LIT);
  auto map = [&intervention_map](unsigned from, unsigned to) {
    intervention_map.at(from) = to;
    intervention_map.at(aiger_not(from)) = aiger_not(to);
  };
  map(0, 0);

  // Map inputs and latches from current
  for (unsigned i = 0; i < witness->num_inputs; ++i) {
    aiger_symbol *l = witness->inputs + i;
    map(l->lit, current.at(l->lit));
  }
  for (unsigned i = 0; i < witness->num_latches; ++i) {
    aiger_symbol *l = witness->latches + i;
    map(l->lit, current.at(l->lit));
  }
  // Intervene "next" literals to point to current in next state
  for (auto [c, n] : interventions) map(n, next.at(c));
  // Reencode and gates
  for (unsigned i = 0; i < witness->num_ands; ++i) {
    aiger_and *a = witness->ands + i;
    assert(intervention_map[a->rhs0] != INVALID_LIT);
    assert(intervention_map[a->rhs1] != INVALID_LIT);
    if (intervention_map[a->lhs] != INVALID_LIT) continue;
    map(a->lhs, conj(intervention_map[a->rhs0], intervention_map[a->rhs1]));
  }

  auto lits = flatten_Q(witness, intervention_map);
  return {disjoin_Q(lits), lits};
}

void simulates(const std::array<predicates, times> &W,
               const std::array<predicates, times> &M,
               const std::vector<unsigned> &Qst_lits_witness,
               const std::vector<unsigned> &Qst_lits_model) {
  { // Reset: R₀[K] ∧ C₀ → R'₀[K] ∧ C'₀
    unsigned reset_antecedent = conj(M[0].RK, M[0].C);
    unsigned reset_consequent = conj(W[0].RK, W[0].C);
    unsigned reset = imply(reset_antecedent, reset_consequent);
    aiger_add_output(check, aiger_not(reset), "Reset");
  }
  { // Transition: F₀₁[K] ∧ C₀ ∧ C₁ ∧ C'₀ → F'₀₁[K] ∧ C'₁
    unsigned transition_antecedent = conj(M[0].FK, M[0].C, M[1].C, W[0].C);
    unsigned transition_consequent = conj(W[0].FK, W[1].C);
    unsigned transition = imply(transition_antecedent, transition_consequent);
    aiger_add_output(check, aiger_not(transition), "Transition");
  }
  { // Safety: C₀ ∧ C'₀ ∧ P'₀ → P₀
    unsigned safety_antecedent = conj(M[0].C, W[0].C, W[0].P);
    unsigned safety_consequent = M[0].P;
    unsigned safety = imply(safety_antecedent, safety_consequent);
    aiger_add_output(check, aiger_not(safety), "Safety");
  }
  { // Liveness: ⋀ᵢ∈{0,1} (Cᵢ ∧ C'ᵢ ∧ P'ᵢ) ∧ F'₀₁[L'] → ⋀q∈Q (q'₀₁ → q₀₁)
    unsigned live_guard{1};
    for (unsigned i = 0; i < 2; ++i)
      live_guard = conj(live_guard, M[i].C, W[i].C, W[i].P);
    unsigned live_antecedent = conj(live_guard, W[0].F);
    unsigned live_consequent{1};
    assert(Qst_lits_witness.size() == Qst_lits_model.size());
    for (unsigned i = 0; i < Qst_lits_witness.size(); i++)
      live_consequent =
          conj(live_consequent, imply(Qst_lits_witness[i], Qst_lits_model[i]));
    unsigned live = imply(live_antecedent, live_consequent);
    aiger_add_output(check, aiger_not(live), "Liveness");
  }
}

void inductive(const std::array<predicates, times> &W) {
  { // Base: R₀[L] ∧ C₀ → P₀
    unsigned base_antecedent = conj(W[0].R, W[0].C);
    unsigned base_consequent = W[0].P;
    unsigned base = imply(base_antecedent, base_consequent);
    aiger_add_output(check, aiger_not(base), "Base");
  }
  { // Induction: F₀₁[L] ∧ C₀ ∧ C₁ ∧ P₀ → P₁
    unsigned inductive_antecedent = conj(W[0].F, W[0].C, W[1].C, W[0].P);
    unsigned inductive_consequent = W[1].P;
    unsigned inductive = imply(inductive_antecedent, inductive_consequent);
    aiger_add_output(check, aiger_not(inductive), "Inductive");
  }
}

void ranked(const std::array<predicates, times> &W, //
            unsigned Qst, unsigned Qtu, unsigned Qsu, unsigned Qts,
            const std::vector<unsigned> &Qst_lits,
            const std::vector<unsigned> &Qtu_lits)

{
  { // Decrease: ⋀ᵢ∈{0,1} (Cᵢ ∧ Pᵢ) ∧ F₀₁[L] → Q₁₀
    unsigned decrease_guard{1};
    for (unsigned i = 0; i < 2; ++i)
      decrease_guard = conj(decrease_guard, W[i].C, W[i].P);
    unsigned decrease_antecedent = conj(decrease_guard, W[0].F);
    unsigned decrease_consequent = Qts;
    unsigned decrease = imply(decrease_antecedent, decrease_consequent);
    aiger_add_output(check, aiger_not(decrease), "Decrease");
  }
  { // Closure: ⋀ᵢ∈{0,1,2} (Cᵢ ∧ Pᵢ) ∧ F₀₁[L] ∧ Q₀₂ → Q₁₂
    unsigned closure_guard{1};
    for (unsigned i = 0; i < 3; ++i)
      closure_guard = conj(closure_guard, W[i].C, W[i].P);
    unsigned closure_antecedent = conj(closure_guard, W[0].F, Qsu);
    unsigned closure_consequent = Qtu;
    unsigned closure = imply(closure_antecedent, closure_consequent);
    aiger_add_output(check, aiger_not(closure), "Closure");
  }
  { // Stable: ⋀ᵢ∈{0,1,2} (Cᵢ ∧ Pᵢ) ∧ F₀₁[L] ∧ F₁₂[L] ∧ Q₀₁ ∧ Q₁₂
    // → ⋀q∈Q (q₀₁ → q₁₂)
    unsigned stable_guard{1};
    for (unsigned i = 0; i < 3; ++i)
      stable_guard = conj(stable_guard, W[i].C, W[i].P);
    unsigned stable_antecedent =
        conj(stable_guard, W[0].F, W[1].F, Qst, Qtu);
    unsigned stable_consequent{1};
    assert(Qst_lits.size() == Qtu_lits.size());
    for (unsigned i = 0; i < Qst_lits.size(); i++)
      stable_consequent =
          conj(stable_consequent, imply(Qst_lits[i], Qtu_lits[i]));
    unsigned stable = imply(stable_antecedent, stable_consequent);
    aiger_add_output(check, aiger_not(stable), "Stable");
  }
}

} // namespace

int main(int argc, char *argv[]) {
  auto check_path = initialize(argc, argv);
  const auto [shared, interventions] = read_mapping();
  if (!valid_shared(shared)) std::cerr << "Invalid shared mapping\n", exit(1);
  if (!stratified(witness, shared))
    std::cerr << "Unmapped witness resets not stratified\n", exit(1);
  const auto map = unroll(shared);
  const auto [W, M] = encode_predicates(map, shared);

  const auto [Qst, Qst_lits] = intervene(interventions, map[0][0], map[0][1]);
  const auto [Qtu, Qtu_lits] = intervene(interventions, map[0][1], map[0][2]);
  const auto Qsu = intervene(interventions, map[0][0], map[0][2]).first;
  const auto Qts = intervene(interventions, map[0][1], map[0][0]).first;
  const auto Qst_lits_model = flatten_Q(model, map[1][0]);

  simulates(W, M, Qst_lits, Qst_lits_model);
  inductive(W);
  ranked(W, Qst, Qtu, Qsu, Qts, Qst_lits, Qtu_lits);

  finalize(check_path);
}
