// Copyright 2011 Google Inc. All Rights Reserved.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "build.h"

#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include <climits>
#include <fstream>
#include <functional>
#include <algorithm>
#include <unordered_map>
#include <unordered_set>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#if defined(__SVR4) && defined(__sun)
#include <sys/termios.h>
#include <unistd.h>
#endif

#include "build_log.h"
#include "clparser.h"
#include "coff_library.h"
#include "debug_flags.h"
#include "depfile_parser.h"
#include "deps_log.h"
#include "disk_interface.h"
#include "graph.h"
#include "metrics.h"
#include "state.h"
#include "status.h"
#include "subprocess.h"
#include "thin_archive.h"
#include "util.h"

using namespace std;

namespace {

/// A CommandRunner that doesn't actually run the commands.
struct DryRunCommandRunner : public CommandRunner {
  virtual ~DryRunCommandRunner() {}

  // Overridden from CommandRunner:
  virtual size_t CanRunMore() const;
  virtual bool StartCommand(Edge* edge);
  virtual bool WaitForCommand(Result* result);

 private:
  queue<Edge*> finished_;
};

size_t DryRunCommandRunner::CanRunMore() const {
  return SIZE_MAX;
}

bool DryRunCommandRunner::StartCommand(Edge* edge) {
  finished_.push(edge);
  return true;
}

bool DryRunCommandRunner::WaitForCommand(Result* result) {
   if (finished_.empty())
     return false;

   result->status = ExitSuccess;
   result->edge = finished_.front();
   finished_.pop();
   return true;
}

}  // namespace

Plan::Plan(Builder* builder)
  : builder_(builder)
  , command_edges_(0)
  , wanted_edges_(0)
{}

void Plan::Reset() {
  command_edges_ = 0;
  wanted_edges_ = 0;
  ready_.clear();
  want_.clear();
}

bool Plan::AddTarget(const Node* target, string* err) {
  targets_.push_back(target);
  return AddSubTarget(target, NULL, err, NULL);
}

bool Plan::AddSubTarget(const Node* node, const Node* dependent, string* err,
                        set<Edge*>* dyndep_walk) {
  Edge* edge = node->in_edge();
  if (!edge) {
     // Leaf node, this can be either a regular input from the manifest
     // (e.g. a source file), or an implicit input from a depfile or dyndep
     // file. In the first case, a dirty flag means the file is missing,
     // and the build should stop. In the second, do not do anything here
     // since there is no producing edge to add to the plan.
     if (node->dirty() && !node->generated_by_dep_loader()) {
       string referenced;
       if (dependent)
         referenced = ", needed by '" + dependent->path() + "',";
       *err = "'" + node->path() + "'" + referenced +
              " missing and no known rule to make it";
     }
     return false;
  }

  if (edge->outputs_ready())
    return false;  // Don't need to do anything.

  // If an entry in want_ does not already exist for edge, create an entry which
  // maps to kWantNothing, indicating that we do not want to build this entry itself.
  pair<map<Edge*, Want>::iterator, bool> want_ins =
    want_.insert(make_pair(edge, kWantNothing));
  Want& want = want_ins.first->second;

  if (dyndep_walk && want == kWantToFinish)
    return false;  // Don't need to do anything with already-scheduled edge.

  // If we do need to build edge and we haven't already marked it as wanted,
  // mark it now.
  if (node->dirty() && want == kWantNothing) {
    want = kWantToStart;
    EdgeWanted(edge);
  }

  if (dyndep_walk)
    dyndep_walk->insert(edge);

  if (!want_ins.second)
    return true;  // We've already processed the inputs.

  for (vector<Node*>::iterator i = edge->inputs_.begin();
       i != edge->inputs_.end(); ++i) {
    if (!AddSubTarget(*i, node, err, dyndep_walk) && !err->empty())
      return false;
  }

  return true;
}

void Plan::EdgeWanted(const Edge* edge) {
  ++wanted_edges_;
  if (!edge->is_phony()) {
    ++command_edges_;
    if (builder_)
      builder_->status_->EdgeAddedToPlan(edge);
  }
}

Edge* Plan::FindWork() {
  if (ready_.empty())
    return NULL;

  Edge* work = ready_.top();
  ready_.pop();
  return work;
}

void Plan::ScheduleWork(map<Edge*, Want>::iterator want_e) {
  if (want_e->second == kWantToFinish) {
    // This edge has already been scheduled.  We can get here again if an edge
    // and one of its dependencies share an order-only input, or if a node
    // duplicates an out edge (see https://github.com/ninja-build/ninja/pull/519).
    // Avoid scheduling the work again.
    return;
  }
  assert(want_e->second == kWantToStart);
  want_e->second = kWantToFinish;

  Edge* edge = want_e->first;
  Pool* pool = edge->pool();
  if (pool->ShouldDelayEdge()) {
    pool->DelayEdge(edge);
    pool->RetrieveReadyEdges(&ready_);
  } else {
    pool->EdgeScheduled(*edge);
    ready_.push(edge);
  }
}

bool Plan::EdgeFinished(Edge* edge, EdgeResult result, string* err) {
  map<Edge*, Want>::iterator e = want_.find(edge);
  assert(e != want_.end());
  bool directly_wanted = e->second != kWantNothing;

  // See if this job frees up any delayed jobs.
  if (directly_wanted)
    edge->pool()->EdgeFinished(*edge);
  edge->pool()->RetrieveReadyEdges(&ready_);

  // The rest of this function only applies to successful commands.
  if (result != kEdgeSucceeded)
    return true;

  if (directly_wanted)
    --wanted_edges_;
  want_.erase(e);
  edge->outputs_ready_ = true;

  // Check off any nodes we were waiting for with this edge.
  for (vector<Node*>::iterator o = edge->outputs_.begin();
       o != edge->outputs_.end(); ++o) {
    if (!NodeFinished(*o, err))
      return false;
  }
  return true;
}

bool Plan::NodeFinished(Node* node, string* err) {
  // If this node provides dyndep info, load it now.
  if (node->dyndep_pending()) {
    assert(builder_ && "dyndep requires Plan to have a Builder");
    // Load the now-clean dyndep file.  This will also update the
    // build plan and schedule any new work that is ready.
    return builder_->LoadDyndeps(node, err);
  }

  // See if we we want any edges from this node.
  for (vector<Edge*>::const_iterator oe = node->out_edges().begin();
       oe != node->out_edges().end(); ++oe) {
    map<Edge*, Want>::iterator want_e = want_.find(*oe);
    if (want_e == want_.end())
      continue;

    // See if the edge is now ready.
    if (!EdgeMaybeReady(want_e, err))
      return false;
  }
  return true;
}

bool Plan::EdgeMaybeReady(map<Edge*, Want>::iterator want_e, string* err) {
  Edge* edge = want_e->first;
  if (edge->AllInputsReady()) {
    if (want_e->second != kWantNothing) {
      ScheduleWork(want_e);
    } else {
      // We do not need to build this edge, but we might need to build one of
      // its dependents.
      if (!EdgeFinished(edge, kEdgeSucceeded, err))
        return false;
    }
  }
  return true;
}

bool Plan::CleanNode(DependencyScan* scan, Node* node, string* err) {
  node->set_dirty(false);

  for (vector<Edge*>::const_iterator oe = node->out_edges().begin();
       oe != node->out_edges().end(); ++oe) {
    // Don't process edges that we don't actually want.
    map<Edge*, Want>::iterator want_e = want_.find(*oe);
    if (want_e == want_.end() || want_e->second == kWantNothing)
      continue;

    // Don't attempt to clean an edge if it failed to load deps.
    if ((*oe)->deps_missing_)
      continue;

    // If all non-order-only inputs for this edge are now clean,
    // we might have changed the dirty state of the outputs.
    vector<Node*>::iterator
        begin = (*oe)->inputs_.begin(),
        end = (*oe)->inputs_.end() - (*oe)->order_only_deps_;
#if __cplusplus < 201703L
#define MEM_FN mem_fun
#else
#define MEM_FN mem_fn  // mem_fun was removed in C++17.
#endif
    if (find_if(begin, end, MEM_FN(&Node::dirty)) == end) {
      // Recompute most_recent_input.
      Node* most_recent_input = NULL;
      for (vector<Node*>::iterator i = begin; i != end; ++i) {
        if (!most_recent_input || (*i)->mtime() > most_recent_input->mtime())
          most_recent_input = *i;
      }

      // Now, this edge is dirty if any of the outputs are dirty.
      // If the edge isn't dirty, clean the outputs and mark the edge as not
      // wanted.
      bool outputs_dirty = false;
      if (!scan->RecomputeOutputsDirty(*oe, most_recent_input,
                                       &outputs_dirty, err)) {
        return false;
      }
      if (!outputs_dirty) {
        for (vector<Node*>::iterator o = (*oe)->outputs_.begin();
             o != (*oe)->outputs_.end(); ++o) {
          if (!CleanNode(scan, *o, err))
            return false;
        }

        want_e->second = kWantNothing;
        --wanted_edges_;
        if (!(*oe)->is_phony()) {
          --command_edges_;
          if (builder_)
            builder_->status_->EdgeRemovedFromPlan(*oe);
        }
      }
    }
  }
  return true;
}

bool Plan::DyndepsLoaded(DependencyScan* scan, const Node* node,
                         const DyndepFile& ddf, string* err) {
  // Recompute the dirty state of all our direct and indirect dependents now
  // that our dyndep information has been loaded.
  if (!RefreshDyndepDependents(scan, node, err))
    return false;

  // We loaded dyndep information for those out_edges of the dyndep node that
  // specify the node in a dyndep binding, but they may not be in the plan.
  // Starting with those already in the plan, walk newly-reachable portion
  // of the graph through the dyndep-discovered dependencies.

  // Find edges in the the build plan for which we have new dyndep info.
  std::vector<DyndepFile::const_iterator> dyndep_roots;
  for (DyndepFile::const_iterator oe = ddf.begin(); oe != ddf.end(); ++oe) {
    Edge* edge = oe->first;

    // If the edge outputs are ready we do not need to consider it here.
    if (edge->outputs_ready())
      continue;

    map<Edge*, Want>::iterator want_e = want_.find(edge);

    // If the edge has not been encountered before then nothing already in the
    // plan depends on it so we do not need to consider the edge yet either.
    if (want_e == want_.end())
      continue;

    // This edge is already in the plan so queue it for the walk.
    dyndep_roots.push_back(oe);
  }

  // Walk dyndep-discovered portion of the graph to add it to the build plan.
  std::set<Edge*> dyndep_walk;
  for (std::vector<DyndepFile::const_iterator>::iterator
       oei = dyndep_roots.begin(); oei != dyndep_roots.end(); ++oei) {
    DyndepFile::const_iterator oe = *oei;
    for (vector<Node*>::const_iterator i = oe->second.implicit_inputs_.begin();
         i != oe->second.implicit_inputs_.end(); ++i) {
      if (!AddSubTarget(*i, oe->first->outputs_[0], err, &dyndep_walk) &&
          !err->empty())
        return false;
    }
  }

  // Add out edges from this node that are in the plan (just as
  // Plan::NodeFinished would have without taking the dyndep code path).
  for (vector<Edge*>::const_iterator oe = node->out_edges().begin();
       oe != node->out_edges().end(); ++oe) {
    map<Edge*, Want>::iterator want_e = want_.find(*oe);
    if (want_e == want_.end())
      continue;
    dyndep_walk.insert(want_e->first);
  }

  // See if any encountered edges are now ready.
  for (set<Edge*>::iterator wi = dyndep_walk.begin();
       wi != dyndep_walk.end(); ++wi) {
    map<Edge*, Want>::iterator want_e = want_.find(*wi);
    if (want_e == want_.end())
      continue;
    if (!EdgeMaybeReady(want_e, err))
      return false;
  }

  return true;
}

bool Plan::RefreshDyndepDependents(DependencyScan* scan, const Node* node,
                                   string* err) {
  // Collect the transitive closure of dependents and mark their edges
  // as not yet visited by RecomputeDirty.
  set<Node*> dependents;
  UnmarkDependents(node, &dependents);

  // Update the dirty state of all dependents and check if their edges
  // have become wanted.
  for (set<Node*>::iterator i = dependents.begin();
       i != dependents.end(); ++i) {
    Node* n = *i;

    // Check if this dependent node is now dirty.  Also checks for new cycles.
    std::vector<Node*> validation_nodes;
    if (!scan->RecomputeDirty(n, &validation_nodes, err))
      return false;

    // Add any validation nodes found during RecomputeDirty as new top level
    // targets.
    for (std::vector<Node*>::iterator v = validation_nodes.begin();
         v != validation_nodes.end(); ++v) {
      if (Edge* in_edge = (*v)->in_edge()) {
        if (!in_edge->outputs_ready() &&
            !AddTarget(*v, err)) {
          return false;
        }
      }
    }
    if (!n->dirty())
      continue;

    // This edge was encountered before.  However, we may not have wanted to
    // build it if the outputs were not known to be dirty.  With dyndep
    // information an output is now known to be dirty, so we want the edge.
    Edge* edge = n->in_edge();
    assert(edge && !edge->outputs_ready());
    map<Edge*, Want>::iterator want_e = want_.find(edge);
    assert(want_e != want_.end());
    if (want_e->second == kWantNothing) {
      want_e->second = kWantToStart;
      EdgeWanted(edge);
    }
  }
  return true;
}

void Plan::UnmarkDependents(const Node* node, set<Node*>* dependents) {
  for (vector<Edge*>::const_iterator oe = node->out_edges().begin();
       oe != node->out_edges().end(); ++oe) {
    Edge* edge = *oe;

    map<Edge*, Want>::iterator want_e = want_.find(edge);
    if (want_e == want_.end())
      continue;

    if (edge->mark_ != Edge::VisitNone) {
      edge->mark_ = Edge::VisitNone;
      for (vector<Node*>::iterator o = edge->outputs_.begin();
           o != edge->outputs_.end(); ++o) {
        if (dependents->insert(*o).second)
          UnmarkDependents(*o, dependents);
      }
    }
  }
}

namespace {

// Heuristic for edge priority weighting.
// Phony edges are free (0 cost), all other edges are weighted equally.
int64_t EdgeWeightHeuristic(Edge *edge) {
  return edge->is_phony() ? 0 : 1;
}

}  // namespace

/// CMake+ patch: the size of a source and of the sources it includes itself
/// ("all.cc" files). Those are looked up from its folder and the ones above.
static int64_t SourceSize(const std::string& path, int depth) {
  std::ifstream file(path.c_str(), std::ios::binary);
  if (!file)
    return 0;
  int64_t bytes = 0;
  std::string line;
  while (std::getline(file, line)) {
    bytes += line.size() + 1;
    const size_t open = line.find('"');
    const size_t close = open == std::string::npos ? open : line.find('"', open + 1);
    if (depth == 0 || close == std::string::npos ||
        line.find("include") > open || line[line.find_first_not_of(" \t")] != '#')
      continue;
    const std::string name = line.substr(open + 1, close - open - 1);
    const size_t dot = name.rfind('.');
    if (dot == std::string::npos || name.compare(dot, 2, ".c") != 0)
      continue;
    std::string dir = path;
    for (int64_t found = 0; !found && dir.find_last_of("/\\") != std::string::npos;) {
      dir.resize(dir.find_last_of("/\\"));
      found = SourceSize(dir + "/" + name, depth - 1);
      bytes += found;
    }
  }
  return bytes;
}

/// CMake+ patch: a guess for a build without any record: a compile takes longer
/// the bigger its sources are, on top of the headers that they all read.
static int64_t FirstBuildWeight(const Edge* edge) {
  int64_t bytes = 10000;
  if (edge->GetBinding("deps").empty())
    return bytes;
  for (size_t i = 0; i < edge->inputs_.size() - edge->order_only_deps_; ++i) {
    if (!edge->inputs_[i]->in_edge())
      bytes += SourceSize(edge->inputs_[i]->path(), 2);
  }
  return bytes;
}

void Plan::ComputeCriticalPath() {
  METRIC_RECORD("ComputeCriticalPath");

  // Convenience class to perform a topological sort of all edges
  // reachable from a set of unique targets. Usage is:
  //
  // 1) Create instance.
  //
  // 2) Call VisitTarget() as many times as necessary.
  //    Note that duplicate targets are properly ignored.
  //
  // 3) Call result() to get a sorted list of edges,
  //    where each edge appears _after_ its parents,
  //    i.e. the edges producing its inputs, in the list.
  //
  struct TopoSort {
    void VisitTarget(const Node* target) {
      Edge* producer = target->in_edge();
      if (producer)
        Visit(producer);
    }

    const std::vector<Edge*>& result() const { return sorted_edges_; }

   private:
    // Implementation note:
    //
    // This is the regular depth-first-search algorithm described
    // at https://en.wikipedia.org/wiki/Topological_sorting, except
    // that:
    //
    // - Edges are appended to the end of the list, for performance
    //   reasons. Hence the order used in result().
    //
    // - Since the graph cannot have any cycles, temporary marks
    //   are not necessary, and a simple set is used to record
    //   which edges have already been visited.
    //
    void Visit(Edge* edge) {
      auto insertion = visited_set_.emplace(edge);
      if (!insertion.second)
        return;

      for (const Node* input : edge->inputs_) {
        Edge* producer = input->in_edge();
        if (producer)
          Visit(producer);
      }
      sorted_edges_.push_back(edge);
    }

    std::unordered_set<Edge*> visited_set_;
    std::vector<Edge*> sorted_edges_;
  };

  TopoSort topo_sort;
  for (const Node* target : targets_) {
    topo_sort.VisitTarget(target);
  }

  const auto& sorted_edges = topo_sort.result();

  // CMake+ (PATCHES.md): an edge weighs what it took last time (.ninja_log,
  // in ms), so long compiles and links on the critical path start first.
  // Edges without a record weigh the mean of those with one; with no
  // records at all, big sources count as long compiles.
  std::unordered_map<Edge*, int64_t> own_weight;  // -1: no record yet
  {
    BuildLog* log = builder_ ? builder_->build_log() : NULL;
    int64_t known_sum = 0, known = 0;
    for (Edge* edge : sorted_edges) {
      int64_t w = EdgeWeightHeuristic(edge) ? -1 : 0;
      if (w && log && !edge->outputs_.empty()) {
        BuildLog::LogEntry* e = log->LookupByOutput(edge->outputs_[0]->path());
        if (e && e->end_time >= e->start_time) {
          w = int64_t(e->end_time - e->start_time) + 1;
          known_sum += w;
          ++known;
        }
      }
      own_weight[edge] = w;
    }
    const int64_t fallback = known ? std::max<int64_t>(1, known_sum / known) : 1;
    for (auto& ew : own_weight)
      if (ew.second < 0) ew.second = known ? fallback : FirstBuildWeight(ew.first);
  }
  for (Edge* edge : sorted_edges)
    edge->set_critical_path_weight(own_weight[edge]);

  // Second propagate / increment weidghts from
  // children to parents. Scan the list
  // in reverse order to do so.
  for (auto reverse_it = sorted_edges.rbegin();
       reverse_it != sorted_edges.rend(); ++reverse_it) {
    Edge* edge = *reverse_it;
    int64_t edge_weight = edge->critical_path_weight();

    for (const Node* input : edge->inputs_) {
      Edge* producer = input->in_edge();
      if (!producer)
        continue;

      int64_t producer_weight = producer->critical_path_weight();
      int64_t candidate_weight = edge_weight + own_weight[producer];
      if (candidate_weight > producer_weight)
        producer->set_critical_path_weight(candidate_weight);
    }
  }
}

void Plan::ScheduleInitialEdges() {
  // Add ready edges to queue.
  assert(ready_.empty());
  std::set<Pool*> pools;

  for (std::map<Edge*, Plan::Want>::iterator it = want_.begin(),
           end = want_.end(); it != end; ++it) {
    Edge* edge = it->first;
    Plan::Want want = it->second;
    if (!(want == kWantToStart && edge->AllInputsReady())) {
      continue;
    }

    Pool* pool = edge->pool();
    if (pool->ShouldDelayEdge()) {
      pool->DelayEdge(edge);
      pools.insert(pool);
    } else {
      ScheduleWork(it);
    }
  }

  // Call RetrieveReadyEdges only once at the end so higher priority
  // edges are retrieved first, not the ones that happen to be first
  // in the want_ map.
  for (std::set<Pool*>::iterator it=pools.begin(),
           end = pools.end(); it != end; ++it) {
    (*it)->RetrieveReadyEdges(&ready_);
  }
}

void Plan::PrepareQueue() {
  ComputeCriticalPath();
  ScheduleInitialEdges();
}

void Plan::Dump() const {
  printf("pending: %d\n", (int)want_.size());
  for (map<Edge*, Want>::const_iterator e = want_.begin(); e != want_.end(); ++e) {
    if (e->second != kWantNothing)
      printf("want ");
    e->first->Dump();
  }
  printf("ready: %d\n", (int)ready_.size());
}

struct RealCommandRunner : public CommandRunner {
  explicit RealCommandRunner(const BuildConfig& config) : config_(config) {}
  virtual ~RealCommandRunner() {}
  virtual size_t CanRunMore() const;
  virtual bool StartCommand(Edge* edge);
  virtual bool StartBatch(const vector<Edge*>& edges);
  virtual bool WaitForCommand(Result* result);
  virtual vector<Edge*> GetActiveEdges();
  virtual void Abort();

  const BuildConfig& config_;
  SubprocessSet subprocs_;
  map<const Subprocess*, Edge*> subproc_to_edge_;

  /// CMake+ patch (Doc 19 P4b): an edge with `preserve = 1` keeps the mtime
  /// of each explicit output whose bytes the command did not change, so a
  /// restat edge cuts off its dependents (early cutoff) without a wrapper
  /// process. Old contents and mtimes, per running edge.
  struct Preserved {
    std::string path, content;
    TimeStamp mtime = 0;
#ifdef _WIN32
    FILETIME time;
#endif
  };
  map<const Subprocess*, vector<Preserved> > preserved_;

  /// CMake+ patch: edges that StartCommand already did itself (thin_archive).
  vector<Edge*> done_;

  /// CMake+ patch: processes that compile several sources (`batch = 1`), into
  /// a folder of their own because cl names the objects itself.
  struct Batch {
    vector<Edge*> edges;
    string dir;
  };
  bool FinishBatch(const Batch& batch, const Result& all);
  map<const Subprocess*, Batch> batches_;
  int batch_count_ = 0;
  map<const Edge*, Result> batch_results_;
};

namespace {

bool ReadWholeFile(const std::string& path, std::string* out) {
  FILE* f = fopen(path.c_str(), "rb");
  if (!f)
    return false;
  char buf[65536];
  size_t n;
  out->clear();
  while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
    out->append(buf, n);
  const bool ok = !ferror(f);
  fclose(f);
  return ok;
}

#ifdef _WIN32
/// Whether a file written from now on gets another time in whole seconds than
/// `written`: link.exe finds changed objects by that. File times come from a
/// clock that can be 16 ms behind.
bool InPastSecond(const FILETIME& written) {
  FILETIME now;
  GetSystemTimeAsFileTime(&now);
  const uint64_t kSecond = 10000000, kMargin = 200000;
  const uint64_t then = (uint64_t)written.dwHighDateTime << 32 | written.dwLowDateTime;
  const uint64_t t = (uint64_t)now.dwHighDateTime << 32 | now.dwLowDateTime;
  return t >= (then / kSecond + 1) * kSecond + kMargin;
}

/// Equal but for the time in the header of a COFF object (without /Brepro,
/// cl writes the time of the compile there). As outputsEquivalent in cmakeplus.
bool SameObject(const std::string& a, const std::string& b) {
  if (a.size() != b.size())
    return false;
  size_t at = 0;
  if (a.size() >= 20) {
    const unsigned first = (unsigned char)a[0] | (unsigned char)a[1] << 8;
    if (first == 0 && a[2] == '\xff' && a[3] == '\xff')
      at = 8;  // /bigobj
    else if (first == 0x8664 || first == 0x014c || first == 0xAA64)
      at = 4;
  }
  return a.compare(0, at, b, 0, at) == 0 &&
         (at == 0 || a.compare(at + 4, string::npos, b, at + 4, string::npos) == 0) &&
         (at != 0 || a == b);
}
#endif

string FileName(const string& path) {
  return path.substr(path.find_last_of("/\\") + 1);
}

/// The command of a compile by cl without its end, ` <source> /Fo<object>`;
/// empty if it is not one that can share a process with others.
string BatchPrefix(const Edge* edge) {
  if (edge->is_phony() || !edge->GetBindingBool("batch") || edge->outputs_.size() != 1 ||
      edge->inputs_.empty() || !edge->outputs_[0]->status_known() || edge->outputs_[0]->exists())
    return "";
  string command = edge->EvaluateCommand();
  const string wrapper = edge->GetBinding("wrapper");
  if (wrapper.empty() || command.compare(0, wrapper.size() + 1, wrapper + " ") != 0)
    return "";
  command.erase(0, wrapper.size() + 1);
  const string end = " " + edge->inputs_[0]->path() + " /Fo" + edge->outputs_[0]->path();
  if (command.size() <= end.size() || command.compare(command.size() - end.size(), string::npos, end) != 0)
    return "";
  command.resize(command.size() - end.size());
  return command;
}

}  // namespace

bool RealCommandRunner::StartBatch(const vector<Edge*>& edges) {
  RealDiskInterface disk;
  Batch batch;
  batch.edges = edges;
  batch.dir = edges[0]->env_->LookupVariable("builddir") + "/batch" + to_string(batch_count_++);
  if (!disk.MakeDirs(batch.dir + "/x"))
    return false;
  string command = BatchPrefix(edges[0]);
  for (size_t i = 0; i < edges.size(); ++i)
    command += " " + edges[i]->inputs_[0]->path();
  Subprocess* subproc = subprocs_.Add(command + " /Fo" + batch.dir + "\\");
  if (!subproc)
    return false;
  batches_[subproc] = batch;
  return true;
}

/// Splits what the process wrote at the names of the sources, which cl prints
/// before it compiles each. False if that or the compile did not work.
bool RealCommandRunner::FinishBatch(const Batch& batch, const Result& all) {
  bool ok = all.success();
  vector<string> outputs(batch.edges.size());
  size_t next = 0;
  for (size_t at = 0; ok && at < all.output.size();) {
    size_t end = all.output.find('\n', at);
    end = end == string::npos ? all.output.size() : end + 1;
    const string line = all.output.substr(at, end - at);
    const string text = line.substr(0, line.find_last_not_of("\r\n") + 1);
    at = end;
    if (next < batch.edges.size() && text == FileName(batch.edges[next]->inputs_[0]->path()))
      ++next;
    else if (next == 0)
      ok = text.empty();
    else if (text.size() > 3 && text.compare(text.size() - 3, 3, "...") == 0 &&
             text.find_first_of(":(") == string::npos)
      continue;  // "Generating Code...", which it only writes for several
    outputs[next ? next - 1 : 0] += line;
  }
  ok = ok && next == batch.edges.size();
  for (size_t i = 0; i < batch.edges.size(); ++i) {
    Edge* edge = batch.edges[i];
    const string source = FileName(edge->inputs_[0]->path());
    const string object = batch.dir + "/" + source.substr(0, source.rfind('.')) + ".obj";
    ok = ok && rename(object.c_str(), edge->outputs_[0]->path().c_str()) == 0;
    if (!ok) {
      remove(object.c_str());
      continue;
    }
    Result& result = batch_results_[edge];
    result.edge = edge;
    result.status = ExitSuccess;
    result.output = outputs[i];
    result.batch = int(batch.edges.size());
    result.batch_index = int(i);
    done_.push_back(edge);
  }
#ifdef _WIN32
  RemoveDirectoryA(batch.dir.c_str());
#else
  rmdir(batch.dir.c_str());
#endif
  return ok;
}

vector<Edge*> RealCommandRunner::GetActiveEdges() {
  vector<Edge*> edges;
  for (map<const Subprocess*, Edge*>::iterator e = subproc_to_edge_.begin();
       e != subproc_to_edge_.end(); ++e)
    edges.push_back(e->second);
  return edges;
}

void RealCommandRunner::Abort() {
  subprocs_.Clear();
}

size_t RealCommandRunner::CanRunMore() const {
  size_t subproc_number =
      subprocs_.running_.size() + subprocs_.finished_.size() + done_.size();

  int64_t capacity = config_.parallelism - subproc_number;

  if (config_.max_load_average > 0.0f) {
    int load_capacity = config_.max_load_average - GetLoadAverage();
    if (load_capacity < capacity)
      capacity = load_capacity;
  }

  if (capacity < 0)
    capacity = 0;

  if (capacity == 0 && subprocs_.running_.empty() && done_.empty())
    // Ensure that we make progress.
    capacity = 1;

  return capacity;
}

bool RealCommandRunner::StartCommand(Edge* edge) {
  string command = edge->EvaluateCommand();
  // CMake+ patch: `wrapper` is the start of the command that only matters when
  // an output already exists (keep its mtime, delete it first). In a build
  // from scratch the tool starts directly: one process less per step.
  const string wrapper = edge->GetBinding("wrapper");
  if (!wrapper.empty() && command.compare(0, wrapper.size() + 1, wrapper + " ") == 0) {
    bool fresh = true;
    for (size_t i = 0; i < edge->outputs_.size(); ++i)
      fresh = fresh && edge->outputs_[i]->status_known() && !edge->outputs_[i]->exists();
    if (fresh)
      command.erase(0, wrapper.size() + 1);
  }
  vector<Preserved> keep;
#ifdef _WIN32
  // CMake+ patch: when there are outputs, Ninja does what the wrapper is for.
  const bool wrapped = !wrapper.empty() && command.compare(0, wrapper.size() + 1, wrapper + " ") == 0;
  if (wrapped && edge->GetBindingBool("remove_first")) {
    for (size_t i = 0; i < edge->outputs_.size(); ++i)
      DeleteFileA(edge->outputs_[i]->path().c_str());
    command.erase(0, wrapper.size() + 1);
  } else if (wrapped && edge->GetBindingBool("preserve")) {
    bool ok = true;
    for (size_t i = 0; ok && i < edge->outputs_.size() - edge->implicit_outs_; ++i) {
      Preserved p;
      p.path = edge->outputs_[i]->path();
      WIN32_FILE_ATTRIBUTE_DATA attrs;
      if (!GetFileAttributesExA(p.path.c_str(), GetFileExInfoStandard, &attrs))
        continue;
      p.time = attrs.ftLastWriteTime;
      ok = InPastSecond(p.time) && ReadWholeFile(p.path, &p.content);
      keep.push_back(p);
    }
    if (ok)
      command.erase(0, wrapper.size() + 1);
    else
      keep.clear();  // the wrapper waits for a new second
  }
#else
  if (edge->GetBindingBool("preserve")) {
    RealDiskInterface disk;
    string err;
    const size_t explicit_outs = edge->outputs_.size() - edge->implicit_outs_;
    for (size_t i = 0; i < explicit_outs; ++i) {
      Preserved p;
      p.path = edge->outputs_[i]->path();
      p.mtime = disk.Stat(p.path, &err);
      if (p.mtime > 0 && ReadWholeFile(p.path, &p.content))
        keep.push_back(p);
    }
  }
  // CMake+ patch: `remove_first = 1` deletes the outputs before the command
  // runs (ar adds to an existing archive), without a shell and an rm.
  if (edge->GetBindingBool("remove_first")) {
    for (size_t i = 0; i < edge->outputs_.size() - edge->implicit_outs_; ++i) {
      const string& path = edge->outputs_[i]->path();
      if (unlink(path.c_str()) != 0 && errno != ENOENT) {
        Error("cannot remove %s: %s", path.c_str(), strerror(errno));
        return false;
      }
    }
  }
#endif
  // CMake+ patch: `thin_archive = 1` says that the command is `ar` making a
  // thin archive of the explicit inputs, `coff_library = 1` that it is lib.exe
  // or llvm-lib making a library of them. Small ones take less time than
  // starting the tool does; large ones would hold up the other commands.
  const size_t kMaxMembers = 256;
  const size_t members = edge->inputs_.size() - edge->implicit_deps_ - edge->order_only_deps_;
  const bool thin = members <= kMaxMembers && edge->GetBindingBool("thin_archive");
  if (thin || (members <= kMaxMembers && edge->GetBindingBool("coff_library"))) {
    const string& archive = edge->outputs_[0]->path();
    vector<string> objects;
    for (size_t i = 0; i < members; ++i)
      objects.push_back(edge->inputs_[i]->path());
    if (thin ? WriteThinArchive(archive, objects) : WriteCoffLibrary(archive, objects)) {
      done_.push_back(edge);
      return true;
    }
  }
  Subprocess* subproc = subprocs_.Add(command, edge->use_console());
  if (!subproc)
    return false;
  subproc_to_edge_.insert(make_pair(subproc, edge));
  if (!keep.empty())
    preserved_[subproc].swap(keep);

  return true;
}

bool RealCommandRunner::WaitForCommand(Result* result) {
  if (!done_.empty()) {
    *result = Result();
    result->status = ExitSuccess;
    result->edge = done_.back();
    done_.pop_back();
    const map<const Edge*, Result>::iterator batched = batch_results_.find(result->edge);
    if (batched != batch_results_.end()) {
      *result = batched->second;
      batch_results_.erase(batched);
    }
    return true;
  }
  Subprocess* subproc;
  while ((subproc = subprocs_.NextFinished()) == NULL) {
    bool interrupted = subprocs_.DoWork();
    if (interrupted)
      return false;
  }

  result->status = subproc->Finish();
  result->output = subproc->GetOutput();

  const map<const Subprocess*, Batch>::iterator b = batches_.find(subproc);
  if (b != batches_.end()) {
    const Batch batch = b->second;
    batches_.erase(b);
    delete subproc;
    if (result->status == ExitInterrupted)
      return true;
    if (!FinishBatch(batch, *result)) {
      // One by one, which gives each its own errors.
      for (size_t i = 0; i < batch.edges.size(); ++i) {
        if (find(done_.begin(), done_.end(), batch.edges[i]) != done_.end())
          continue;
        if (!StartCommand(batch.edges[i])) {
          result->edge = batch.edges[i];
          result->status = ExitFailure;
          return true;
        }
      }
    }
    return WaitForCommand(result);
  }

  map<const Subprocess*, Edge*>::iterator e = subproc_to_edge_.find(subproc);
  result->edge = e->second;
  subproc_to_edge_.erase(e);

#ifndef _WIN32
  // CMake+ patch: with `dwo_link = 1` the object holds its split debug
  // information itself; the .dwo that debuggers look for is the same file.
  if (result->success() && result->edge->GetBindingBool("dwo_link")) {
    const string& object = result->edge->outputs_[0]->path();
    for (size_t i = 1; i < result->edge->outputs_.size(); ++i) {
      const string& dwo = result->edge->outputs_[i]->path();
      unlink(dwo.c_str());
      string content;
      RealDiskInterface disk;
      // Copied where the file system has no hard links.
      if (link(object.c_str(), dwo.c_str()) != 0 &&
          !(ReadWholeFile(object, &content) && disk.WriteFile(dwo, content))) {
        result->output += "cannot write " + dwo + ": " + strerror(errno) + "\n";
        result->status = ExitFailure;
      }
    }
  }
#endif

  map<const Subprocess*, vector<Preserved> >::iterator p = preserved_.find(subproc);
  if (p != preserved_.end()) {
#ifndef _WIN32
    if (result->success()) {
      for (size_t i = 0; i < p->second.size(); ++i) {
        const Preserved& old = p->second[i];
        string now;
        if (!ReadWholeFile(old.path, &now) || now != old.content)
          continue;
        struct timespec times[2];
        times[0].tv_sec = 0;
        times[0].tv_nsec = UTIME_OMIT;
        times[1].tv_sec = old.mtime / 1000000000LL;
        times[1].tv_nsec = old.mtime % 1000000000LL;
        utimensat(AT_FDCWD, old.path.c_str(), times, 0);
      }
    }
#endif
#ifdef _WIN32
    for (size_t i = 0; result->success() && i < p->second.size(); ++i) {
      const Preserved& old = p->second[i];
      string now;
      if (!ReadWholeFile(old.path, &now) || !SameObject(old.content, now))
        continue;
      HANDLE f = CreateFileA(old.path.c_str(), FILE_WRITE_ATTRIBUTES,
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             NULL, OPEN_EXISTING, 0, NULL);
      if (f == INVALID_HANDLE_VALUE)
        continue;
      SetFileTime(f, NULL, NULL, &old.time);
      CloseHandle(f);
    }
#endif
    preserved_.erase(p);
  }

  delete subproc;
  return true;
}

Builder::Builder(State* state, const BuildConfig& config,
                 BuildLog* build_log, DepsLog* deps_log,
                 DiskInterface* disk_interface, Status *status,
                 int64_t start_time_millis)
    : state_(state), config_(config), plan_(this), status_(status),
      start_time_millis_(start_time_millis), disk_interface_(disk_interface),
      scan_(state, build_log, deps_log, disk_interface,
            &config_.depfile_parser_options) {
  lock_file_path_ = ".ninja_lock";
  string build_dir = state_->bindings_.LookupVariable("builddir");
  if (!build_dir.empty())
    lock_file_path_ = build_dir + "/" + lock_file_path_;
}

Builder::~Builder() {
  Cleanup();
}

void Builder::Cleanup() {
  if (command_runner_.get()) {
    vector<Edge*> active_edges = command_runner_->GetActiveEdges();
    command_runner_->Abort();

    for (vector<Edge*>::iterator e = active_edges.begin();
         e != active_edges.end(); ++e) {
      string depfile = (*e)->GetUnescapedDepfile();
      for (vector<Node*>::iterator o = (*e)->outputs_.begin();
           o != (*e)->outputs_.end(); ++o) {
        // Only delete this output if it was actually modified.  This is
        // important for things like the generator where we don't want to
        // delete the manifest file if we can avoid it.  But if the rule
        // uses a depfile, always delete.  (Consider the case where we
        // need to rebuild an output because of a modified header file
        // mentioned in a depfile, and the command touches its depfile
        // but is interrupted before it touches its output file.)
        string err;
        TimeStamp new_mtime = disk_interface_->Stat((*o)->path(), &err);
        if (new_mtime == -1)  // Log and ignore Stat() errors.
          status_->Error("%s", err.c_str());
        if (!depfile.empty() || (*o)->mtime() != new_mtime)
          disk_interface_->RemoveFile((*o)->path());
      }
      if (!depfile.empty())
        disk_interface_->RemoveFile(depfile);
    }
  }

  string err;
  if (disk_interface_->Stat(lock_file_path_, &err) > 0)
    disk_interface_->RemoveFile(lock_file_path_);
}

Node* Builder::AddTarget(const string& name, string* err) {
  Node* node = state_->LookupNode(name);
  if (!node) {
    *err = "unknown target: '" + name + "'";
    return NULL;
  }
  if (!AddTarget(node, err))
    return NULL;
  return node;
}

bool Builder::AddTarget(Node* target, string* err) {
  std::vector<Node*> validation_nodes;
  if (!scan_.RecomputeDirty(target, &validation_nodes, err))
    return false;

  Edge* in_edge = target->in_edge();
  if (!in_edge || !in_edge->outputs_ready()) {
    if (!plan_.AddTarget(target, err)) {
      return false;
    }
  }

  // Also add any validation nodes found during RecomputeDirty as top level
  // targets.
  for (std::vector<Node*>::iterator n = validation_nodes.begin();
       n != validation_nodes.end(); ++n) {
    if (Edge* validation_in_edge = (*n)->in_edge()) {
      if (!validation_in_edge->outputs_ready() &&
          !plan_.AddTarget(*n, err)) {
        return false;
      }
    }
  }

  return true;
}

bool Builder::AlreadyUpToDate() const {
  return !plan_.more_to_do();
}

bool Builder::Build(string* err) {
  assert(!AlreadyUpToDate());
  plan_.PrepareQueue();

  int pending_commands = 0;
  int failures_allowed = config_.failures_allowed;

  // Set up the command runner if we haven't done so already.
  if (!command_runner_.get()) {
    if (config_.dry_run)
      command_runner_.reset(new DryRunCommandRunner);
    else
      command_runner_.reset(new RealCommandRunner(config_));
  }

  // We are about to start the build process.
  status_->BuildStarted();

  // This main loop runs the entire build process.
  // It is structured like this:
  // First, we attempt to start as many commands as allowed by the
  // command runner.
  // Second, we attempt to wait for / reap the next finished command.
  while (plan_.more_to_do()) {
    // See if we can start any more commands.
    if (failures_allowed) {
      size_t capacity = command_runner_->CanRunMore();
      while (capacity > 0) {
        Edge* edge = plan_.FindWork();
        if (!edge)
          break;

        if (edge->GetBindingBool("generator")) {
          scan_.build_log()->Close();
        }

        const vector<Edge*> batch = FindBatch(edge);
        pending_commands += int(batch.size());
        if (!StartEdge(edge, err, batch)) {
          Cleanup();
          status_->BuildFinished();
          return false;
        }

        if (edge->is_phony()) {
          if (!plan_.EdgeFinished(edge, Plan::kEdgeSucceeded, err)) {
            Cleanup();
            status_->BuildFinished();
            return false;
          }
        } else {
          ++pending_commands;

          --capacity;

          // Re-evaluate capacity.
          size_t current_capacity = command_runner_->CanRunMore();
          if (current_capacity < capacity)
            capacity = current_capacity;
        }
      }

       // We are finished with all work items and have no pending
       // commands. Therefore, break out of the main loop.
       if (pending_commands == 0 && !plan_.more_to_do()) break;
    }

    // See if we can reap any finished commands.
    if (pending_commands) {
      CommandRunner::Result result;
      if (!command_runner_->WaitForCommand(&result) ||
          result.status == ExitInterrupted) {
        Cleanup();
        status_->BuildFinished();
        *err = "interrupted by user";
        return false;
      }

      --pending_commands;
      const int unity_deferred = unity_deferred_;
      if (!FinishCommand(&result, err)) {
        Cleanup();
        status_->BuildFinished();
        return false;
      }

      if (!result.success() && unity_deferred_ == unity_deferred) {
        if (failures_allowed)
          failures_allowed--;
      }

      // We made some progress; start the main loop over.
      continue;
    }

    // If we get here, we cannot make any more progress.
    status_->BuildFinished();
    if (failures_allowed == 0) {
      if (config_.failures_allowed > 1)
        *err = "subcommands failed";
      else
        *err = "subcommand failed";
    } else if (failures_allowed < config_.failures_allowed)
      *err = "cannot make progress due to previous errors";
    else if (unity_deferred_)
      *err = "some sources do not compile together in a unity chunk";
    else
      *err = "stuck [this is a bug]";

    return false;
  }

  status_->BuildFinished();
  return true;
}

/// CMake+ patch: cl takes less time for several sources at once than for one
/// after the other. Only while that leaves enough for every core, and few at a
/// time: the last compiles of a build have to end together.
vector<Edge*> Builder::FindBatch(Edge* first) {
  const size_t kSources = 4, kLook = 64;
  vector<Edge*> batch, others;
  const size_t enough = size_t(config_.parallelism) * kSources * 2;
  if (config_.dry_run || plan_.ready_count() < enough)
    return batch;
  const string prefix = BatchPrefix(first);
  if (prefix.empty())
    return batch;
  const auto name = [](const Edge* edge) {
    string s = FileName(edge->inputs_[0]->path());
    s.resize(min(s.size(), s.rfind('.')));
    transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return char(tolower(c)); });
    return s;
  };
  set<string> names;
  names.insert(name(first));
  for (size_t i = 0; i < kLook && batch.size() + 1 < kSources; ++i) {
    Edge* edge = plan_.FindWork();
    if (!edge)
      break;
    if (BatchPrefix(edge) == prefix && names.insert(name(edge)).second)
      batch.push_back(edge);
    else
      others.push_back(edge);
  }
  for (size_t i = 0; i < others.size(); ++i)
    plan_.ReturnWork(others[i]);
  return batch;
}

bool Builder::StartEdge(Edge* edge, string* err, const vector<Edge*>& batch) {
  METRIC_RECORD("StartEdge");
  if (edge->is_phony())
    return true;

  // CMake+ patch: the others of the batch first, without a command.
  for (size_t i = 0; i < batch.size(); ++i) {
    if (!PrepareEdge(batch[i], err))
      return false;
  }
  if (!PrepareEdge(edge, err))
    return false;
  vector<Edge*> edges(1, edge);
  edges.insert(edges.end(), batch.begin(), batch.end());
  bool started = !batch.empty() && command_runner_->StartBatch(edges);
  // start commands computing and run them
  for (size_t i = 0; !started && i < edges.size(); ++i) {
    if (!command_runner_->StartCommand(edges[i])) {
      err->assign("command '" + edges[i]->EvaluateCommand() + "' failed.");
      return false;
    }
  }
  return true;
}

bool Builder::PrepareEdge(Edge* edge, string* err) {

  int64_t start_time_millis = GetTimeMillis() - start_time_millis_;
  running_edges_.insert(make_pair(edge, start_time_millis));

  status_->BuildEdgeStarted(edge, start_time_millis);

  TimeStamp build_start = config_.dry_run ? 0 : -1;

  // Create directories necessary for outputs and remember the current
  // filesystem mtime to record later
  // XXX: this will block; do we care?
  for (vector<Node*>::iterator o = edge->outputs_.begin();
       o != edge->outputs_.end(); ++o) {
    if (!disk_interface_->MakeDirs((*o)->path()))
      return false;
    if (build_start == -1) {
      disk_interface_->WriteFile(lock_file_path_, "");
      build_start = disk_interface_->Stat(lock_file_path_, err);
      if (build_start == -1)
        build_start = 0;
    }
  }

  edge->command_start_time_ = build_start;

  // Create response file, if needed
  // XXX: this may also block; do we care?
  string rspfile = edge->GetUnescapedRspfile();
  if (!rspfile.empty()) {
    string content = edge->GetBinding("rspfile_content");
    if (!disk_interface_->WriteFile(rspfile, content))
      return false;
  }

  return true;
}

/// CMake+ patch: cmakeplus sets CMAKEPLUS_UNITY_RETRY and compiles the sources
/// that do not work in a unity chunk on their own afterwards, so a chunk
/// (`unity = 1`) that never compiled, or a link with chunks that never worked,
/// leaves its errors in <output>.unity-failed and does not stop the build.
/// After a first success, a failure is a real error. The same goes for the
/// precompiled headers that cmakeplus chose and their users (`unity = pch`).
bool Builder::DeferUnityFailure(Edge* edge, const CommandRunner::Result& result) {
  if (result.status != ExitFailure || !getenv("CMAKEPLUS_UNITY_RETRY") ||
      !edge->GetBindingBool("unity"))
    return false;
  const string& output = edge->outputs_[0]->path();
  if (scan_.build_log()) {
    const BuildLog::LogEntry* entry = scan_.build_log()->LookupByOutput(output);
    if (entry && (edge->GetBinding("deps").empty() ||
                  edge->GetBinding("unity") == "pch" ||
                  edge->inputs_[0]->mtime() <= entry->mtime))
      return false;
  }
  if (!disk_interface_->WriteFile(output + ".unity-failed", result.output))
    return false;
  ++unity_deferred_;
  return true;
}

bool Builder::FinishCommand(CommandRunner::Result* result, string* err) {
  METRIC_RECORD("FinishCommand");

  Edge* edge = result->edge;

  // First try to extract dependencies from the result, if any.
  // This must happen first as it filters the command output (we want
  // to filter /showIncludes output, even on compile failure) and
  // extraction itself can fail, which makes the command fail from a
  // build perspective.
  vector<Node*> deps_nodes;
  string deps_type = edge->GetBinding("deps");
  const string deps_prefix = edge->GetBinding("msvc_deps_prefix");
  if (!deps_type.empty()) {
    string extract_err;
    if (!ExtractDeps(result, deps_type, deps_prefix, &deps_nodes,
                     &extract_err) &&
        result->success()) {
      if (!result->output.empty())
        result->output.append("\n");
      result->output.append(extract_err);
      result->status = ExitFailure;
    }
  }

  int64_t start_time_millis, end_time_millis;
  RunningEdgeMap::iterator it = running_edges_.find(edge);
  start_time_millis = it->second;
  end_time_millis = GetTimeMillis() - start_time_millis_;
  running_edges_.erase(it);
  if (result->batch > 1) {  // CMake+ patch: its share
    const int64_t share = (end_time_millis - start_time_millis) / result->batch;
    start_time_millis += share * result->batch_index;
    end_time_millis = start_time_millis + share;
  }

  if (DeferUnityFailure(edge, *result)) {
    status_->BuildEdgeFinished(edge, start_time_millis, end_time_millis, true, "");
    return plan_.EdgeFinished(edge, Plan::kEdgeFailed, err);
  }

  status_->BuildEdgeFinished(edge, start_time_millis, end_time_millis,
                             result->success(), result->output);

  // The rest of this function only applies to successful commands.
  if (!result->success()) {
    return plan_.EdgeFinished(edge, Plan::kEdgeFailed, err);
  }

  // Restat the edge outputs
  TimeStamp record_mtime = 0;
  if (!config_.dry_run) {
    const bool restat = edge->GetBindingBool("restat");
    const bool generator = edge->GetBindingBool("generator");
    bool node_cleaned = false;
    record_mtime = edge->command_start_time_;

    // restat and generator rules must restat the outputs after the build
    // has finished. if record_mtime == 0, then there was an error while
    // attempting to touch/stat the temp file when the edge started and
    // we should fall back to recording the outputs' current mtime in the
    // log.
    if (record_mtime == 0 || restat || generator) {
      for (vector<Node*>::iterator o = edge->outputs_.begin();
           o != edge->outputs_.end(); ++o) {
        TimeStamp new_mtime = disk_interface_->Stat((*o)->path(), err);
        if (new_mtime == -1)
          return false;
        if (new_mtime > record_mtime)
          record_mtime = new_mtime;
        if ((*o)->mtime() == new_mtime && restat) {
          // The rule command did not change the output.  Propagate the clean
          // state through the build graph.
          // Note that this also applies to nonexistent outputs (mtime == 0).
          if (!plan_.CleanNode(&scan_, *o, err))
            return false;
          node_cleaned = true;
        }
      }
    }
    if (node_cleaned) {
      record_mtime = edge->command_start_time_;
    }
  }

  if (!plan_.EdgeFinished(edge, Plan::kEdgeSucceeded, err))
    return false;

  // Delete any left over response file.
  string rspfile = edge->GetUnescapedRspfile();
  if (!rspfile.empty() && !g_keep_rsp)
    disk_interface_->RemoveFile(rspfile);

  if (scan_.build_log()) {
    if (!scan_.build_log()->RecordCommand(edge, start_time_millis,
                                          end_time_millis, record_mtime)) {
      *err = string("Error writing to build log: ") + strerror(errno);
      return false;
    }
  }

  if (!deps_type.empty() && !config_.dry_run) {
    assert(!edge->outputs_.empty() && "should have been rejected by parser");
    // CMake+ patch: deps are read back only for outputs_[0] (graph.cc
    // LoadDepsFromLog), so record them only there. Split-DWARF compiles have
    // a .dwo second output; recording it too doubled the log.
    for (std::vector<Node*>::const_iterator o = edge->outputs_.begin();
         o != edge->outputs_.begin() + 1; ++o) {
      TimeStamp deps_mtime = disk_interface_->Stat((*o)->path(), err);
      if (deps_mtime == -1)
        return false;
      if (!scan_.deps_log()->RecordDeps(*o, deps_mtime, deps_nodes)) {
        *err = std::string("Error writing to deps log: ") + strerror(errno);
        return false;
      }
    }
  }
  return true;
}

bool Builder::ExtractDeps(CommandRunner::Result* result,
                          const string& deps_type,
                          const string& deps_prefix,
                          vector<Node*>* deps_nodes,
                          string* err) {
  if (deps_type == "msvc") {
    CLParser parser;
    string output;
    if (!parser.Parse(result->output, deps_prefix, &output, err))
      return false;
    result->output = output;
    for (set<string>::iterator i = parser.includes_.begin();
         i != parser.includes_.end(); ++i) {
      // ~0 is assuming that with MSVC-parsed headers, it's ok to always make
      // all backslashes (as some of the slashes will certainly be backslashes
      // anyway). This could be fixed if necessary with some additional
      // complexity in IncludesNormalize::Relativize.
      deps_nodes->push_back(state_->GetNode(*i, ~0u));
    }
  } else if (deps_type == "gcc") {
    string depfile = result->edge->GetUnescapedDepfile();
    if (depfile.empty()) {
      *err = string("edge with deps=gcc but no depfile makes no sense");
      return false;
    }

    // Read depfile content.  Treat a missing depfile as empty.
    string content;
    switch (disk_interface_->ReadFile(depfile, &content, err)) {
    case DiskInterface::Okay:
      break;
    case DiskInterface::NotFound:
      err->clear();
      break;
    case DiskInterface::OtherError:
      return false;
    }
    if (content.empty())
      return true;

    DepfileParser deps(config_.depfile_parser_options);
    if (!deps.Parse(&content, err))
      return false;

    // XXX check depfile matches expected output.
    deps_nodes->reserve(deps.ins_.size());
    for (vector<StringPiece>::iterator i = deps.ins_.begin();
         i != deps.ins_.end(); ++i) {
      uint64_t slash_bits;
      CanonicalizePath(const_cast<char*>(i->str_), &i->len_, &slash_bits);
      deps_nodes->push_back(state_->GetNode(*i, slash_bits));
    }

    if (!g_keep_depfile) {
      if (disk_interface_->RemoveFile(depfile) < 0) {
        *err = string("deleting depfile: ") + strerror(errno) + string("\n");
        return false;
      }
    }
  } else {
    Fatal("unknown deps type '%s'", deps_type.c_str());
  }

  return true;
}

bool Builder::LoadDyndeps(Node* node, string* err) {
  status_->BuildLoadDyndeps();

  // Load the dyndep information provided by this node.
  DyndepFile ddf;
  if (!scan_.LoadDyndeps(node, &ddf, err))
    return false;

  // Update the build plan to account for dyndep modifications to the graph.
  if (!plan_.DyndepsLoaded(&scan_, node, ddf, err))
    return false;

  return true;
}
