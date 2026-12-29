/*--------------------------------------------------------------------------------
 * pg_middleout.c
 *		A library to provide core Postgres with unconventional paths that may
 *		be more effective.
 *
 * Memoize Subplan
 *
 * Pass through the path tree at the end of optimisation stage and find
 * any not transformed subplans.
 * Insert into the head of such (parameterised) subplan Memoize node to reduce
 * number of the subplan evaluations if predicted that the incoming parameter
 * set may have multiple duplicates.
 *
 * Copyright (c) 2026, Andrei Lepikhov
 *
 * Portions of this file are derived from the PostgreSQL source, which is:
 * Portions Copyright (c) 1996-2025, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 * Released under the MIT License; see the LICENSE file in this directory for
 * the full text.
 *
 * IDENTIFICATION
 *	  contrib/pg_middleout/pg_middleout.c
 *--------------------------------------------------------------------------------
 */

#include "postgres.h"

#include "access/htup_details.h"	/* SizeofHeapTupleHeader */
#include "catalog/pg_operator.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/clauses.h"	/* contain_subplans */
#include "optimizer/cost.h" /* enable_memoize */
#include "optimizer/optimizer.h"
#include "optimizer/paths.h"
#include "optimizer/pathnode.h"
#include "optimizer/planner.h"
#include "optimizer/restrictinfo.h"
#include "parser/parse_collate.h"
#include "parser/parse_coerce.h"
#include "parser/parse_oper.h"
#include "parser/parsetree.h"
#include "utils/guc.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/numeric.h"
#include "utils/syscache.h"
#include "math.h"

#include "pg_middleout.h"

/*
 * MemoizePath.calls was renamed to est_calls in PostgreSQL 19 (it is shown by
 * EXPLAIN there); keep building against both.
 */
#if PG_VERSION_NUM >= 190000
#define MEMOIZE_EST_CALLS(mpath)	((mpath)->est_calls)
#else
#define MEMOIZE_EST_CALLS(mpath)	((mpath)->calls)
#endif

PG_MODULE_MAGIC_EXT(
					.name = EXTENSION_NAME,
					.version = "0.1.0"
);

void		_PG_init(void);

static bool enable_memoize_subplan = true;
static bool force_memoize_subplan = false;

static create_upper_paths_hook_type upper_paths_hook_next = NULL;

static void upper_paths_hook(PlannerInfo *root, UpperRelationKind stage,
							 RelOptInfo *input_rel, RelOptInfo *output_rel,
							 void *extra);

#include "utils/selfuncs.h"
#include "utils/typcache.h"
#include "optimizer/planmain.h"
#include "miscadmin.h"
#include "executor/nodeMemoize.h"

/*
 * State threaded through the path-tree walk.
 *
 * root				the top query's PlannerInfo.
 * calls			current estimate of how many times the SubPlan under
 *					inspection will be executed (drives the Memoize costing).
 * loops			how many times the path node being visited is executed: the
 *					product of the outer row counts of the Nested Loops above it
 *					and of the parallel divisor of a Gather above it.
 * visited_targets	PathTargets already probed, so a target shared by several
 *					paths is not processed twice.
 * memoize			whether Memoize may be inserted; the walk also runs when
 *					only KeyedLookup is enabled.
 * agg_input_calls	how many times the arguments of an aggregate of the path
 *					node being probed are evaluated: its input rows. 0 if the
 *					node doesn't aggregate.
 * agg_output_calls	how many times the direct arguments of an ordered-set
 *					aggregate of that node are evaluated: its groups, before
 *					HAVING.
 * parallel			whether the path node being visited is below a Gather, so
 *					runs in several processes.
 */
typedef struct PathWalkerCtx
{
	PlannerInfo *root;
	double		calls;
	double		loops;
	List	   *visited_targets;
	bool		memoize;
	double		agg_input_calls;
	double		agg_output_calls;
	bool		parallel;
}			PathWalkerCtx;

static bool subplan_hunter_path_walker(Node *node, void *context);


/*
 * Helper macros for path_tree_walker(): WALK recurses into one child path,
 * LIST_WALK into a list of child paths. Both assume 'walker' and 'context'
 * are in scope, following the tree_walker_callback convention.
 */
#define WALK(n) walker((Node *) (n), context)
#define LIST_WALK(l) path_tree_walker((Node *) (l), walker, context)

/*
 * path_tree_walker
 *		Recurse through a Path tree, invoking 'walker' on each child Path.
 *
 * The structural counterpart of expression_tree_walker() for paths: it knows
 * how to descend into every Path type's child path(s), while the caller's
 * 'walker' inspects the nodes. Returns true as soon as 'walker' does, following
 * the usual early-out walker convention. Errors out on an unrecognised path
 * type so a newly added node type can't be silently skipped.
 */
static bool
path_tree_walker(Node *node, tree_walker_callback walker, void *context)

{
	ListCell   *temp;

	if (node == NULL)
		return false;

	switch (nodeTag(node))
	{
		case T_List:
			foreach(temp, (List *) node)
			{
				if (WALK(lfirst(temp)))
					return true;
			}
			break;
		case T_Path:
		case T_IndexPath:
		case T_TidPath:
		case T_TidRangePath:
		case T_GroupResultPath:
#if PG_VERSION_NUM >= 170000
		case T_JsonTablePath:
#endif
			/* End point */
			break;
		case T_BitmapHeapPath:
			{
				BitmapHeapPath *path = (BitmapHeapPath *) node;

				if (LIST_WALK(path->bitmapqual))
					return true;
				break;
			}
		case T_BitmapAndPath:
			{
				BitmapAndPath *path = (BitmapAndPath *) node;

				if (LIST_WALK(path->bitmapquals))
					return true;
				break;
			}
		case T_BitmapOrPath:
			{
				BitmapOrPath *path = (BitmapOrPath *) node;

				if (LIST_WALK(path->bitmapquals))
					return true;
				break;
			}
		case T_CustomPath:
			{
				CustomPath *path = (CustomPath *) node;

				if (LIST_WALK(path->custom_paths))
					return true;
				break;
			}
		case T_AppendPath:
			{
				AppendPath *path = (AppendPath *) node;

				if (LIST_WALK(path->subpaths))
					return true;
				break;
			}
		case T_MergeAppendPath:
			{
				MergeAppendPath *path = (MergeAppendPath *) node;

				if (LIST_WALK(path->subpaths))
					return true;
				break;
			}
		case T_SubqueryScanPath:
			{
				SubqueryScanPath *path = (SubqueryScanPath *) node;

				if (WALK(path->subpath))
					return true;
				break;
			}
		case T_GroupPath:
			{
				GroupPath  *path = (GroupPath *) node;

				if (WALK(path->subpath))
					return true;
				break;
			}
		case T_LimitPath:
			{
				LimitPath  *path = (LimitPath *) node;

				if (WALK(path->subpath))
					return true;
				break;
			}
		case T_AggPath:
			{
				AggPath    *path = (AggPath *) node;

				if (WALK(path->subpath))
					return true;
				break;
			}
		case T_MemoizePath:
			{
				MemoizePath *path = (MemoizePath *) node;

				if (WALK(path->subpath))
					return true;
				break;
			}
		case T_SortPath:
			{
				SortPath   *path = (SortPath *) node;

				if (WALK(path->subpath))
					return true;
				break;
			}
		case T_IncrementalSortPath:
			{
				IncrementalSortPath *path = (IncrementalSortPath *) node;

				if (WALK(path->spath.subpath))
					return true;
				break;
			}
		case T_MaterialPath:
			{
				MaterialPath *path = (MaterialPath *) node;

				if (WALK(path->subpath))
					return true;
				break;
			}
		case T_LockRowsPath:
			{
				LockRowsPath *path = (LockRowsPath *) node;

				if (WALK(path->subpath))
					return true;
				break;
			}
		case T_ModifyTablePath:
			{
				ModifyTablePath *path = (ModifyTablePath *) node;

				if (WALK(path->subpath))
					return true;
				break;
			}
		case T_ForeignPath:
			{
				ForeignPath *path = (ForeignPath *) node;

				if (WALK(path->fdw_outerpath))
					return true;
				break;
			}
		case T_UniquePath:
			{
				UniquePath *path = (UniquePath *) node;

				if (WALK(path->subpath))
					return true;
				break;
			}
		case T_GatherPath:
			{
				GatherPath *path = (GatherPath *) node;

				if (WALK(path->subpath))
					return true;
				break;
			}
		case T_GatherMergePath:
			{
				GatherMergePath *path = (GatherMergePath *) node;

				if (WALK(path->subpath))
					return true;
				break;
			}
		case T_ProjectionPath:
			{
				ProjectionPath *path = (ProjectionPath *) node;

				if (WALK(path->subpath))
					return true;
				break;
			}
		case T_ProjectSetPath:
			{
				ProjectSetPath *path = (ProjectSetPath *) node;

				if (WALK(path->subpath))
					return true;
				break;
			}
		case T_GroupingSetsPath:
			{
				GroupingSetsPath *path = (GroupingSetsPath *) node;

				if (WALK(path->subpath))
					return true;
				break;
			}
		case T_MinMaxAggPath:
			{
				MinMaxAggPath *path = (MinMaxAggPath *) node;
				ListCell   *lc;

				foreach(lc, path->mmaggregates)
				{
					MinMaxAggInfo *mminfo = (MinMaxAggInfo *) lfirst(lc);

					if (WALK(mminfo->path))
						return true;
				}
				break;
			}
		case T_WindowAggPath:
			{
				WindowAggPath *path = (WindowAggPath *) node;

				if (WALK(path->subpath))
					return true;
				break;
			}
		case T_RecursiveUnionPath:
			{
				RecursiveUnionPath *path = (RecursiveUnionPath *) node;

				if (WALK(path->leftpath))
					return true;
				if (WALK(path->rightpath))
					return true;
				break;
			}
		case T_SetOpPath:
			{
				SetOpPath  *path = (SetOpPath *) node;
#if PG_VERSION_NUM < 180000
				if (WALK(path->subpath))
					return true;
#else
				if (WALK(path->leftpath))
					return true;
				if (WALK(path->rightpath))
					return true;
#endif
				break;
			}
		case T_NestPath:
			{
				NestPath   *path = (NestPath *) node;

				if (WALK(path->jpath.innerjoinpath))
					return true;
				if (WALK(path->jpath.outerjoinpath))
					return true;
				break;
			}
		case T_MergePath:
			{
				MergePath  *path = (MergePath *) node;

				if (WALK(path->jpath.innerjoinpath))
					return true;
				if (WALK(path->jpath.outerjoinpath))
					return true;
				break;
			}
		case T_HashPath:
			{
				HashPath   *path = (HashPath *) node;

				if (WALK(path->jpath.innerjoinpath))
					return true;
				if (WALK(path->jpath.outerjoinpath))
					return true;
				break;
			}
		default:
			elog(ERROR, "unrecognized node type: %d",
				 (int) nodeTag(node));
			break;
	}
	return false;
}

#undef LIST_WALK
#undef WALK

/*
 * relation_byte_size
 *		Estimate the in-memory byte size of a relation of 'tuples' rows with the
 *		given average 'width'. Copied from costsize.c; used to size Memoize
 *		cache entries.
 */
static double
relation_byte_size(double tuples, int width)
{
	return tuples * (MAXALIGN(width) + MAXALIGN(SizeofHeapTupleHeader));
}

/*
 * get_expr_width
 *		Estimate the average width, in bytes, of the value produced by the
 *		given expression, from its result type and typmod.
 */
static int32
get_expr_width(const Node *expr)
{
	int32		width;

	width = get_typavgwidth(exprType(expr), exprTypmod(expr));
	Assert(width > 0);
	return width;
}

/*
 * Find the planner subroot of a subquery or non-recursive CTE that the Var
 * refers to, or NULL. The CTE lookup follows examine_simple_variable(), but
 * gives up quietly where core would throw an error.
 */
static PlannerInfo *
subquery_subroot(PlannerInfo *root, Var *var)
{
	RangeTblEntry *rte = planner_rt_fetch(var->varno, root);

	if (rte->rtekind == RTE_SUBQUERY && !rte->inh && !rte->security_barrier)
	{
		RelOptInfo *rel = root->simple_rel_array[var->varno];

		return rel ? rel->subroot : NULL;
	}

	if (rte->rtekind == RTE_CTE && !rte->self_reference)
	{
		PlannerInfo *cteroot = root;
		Index		levelsup = rte->ctelevelsup;
		ListCell   *lc;
		int			ndx = 0;
		int			plan_id;

		while (levelsup-- > 0)
		{
			cteroot = cteroot->parent_root;
			if (cteroot == NULL)
				return NULL;
		}

		foreach(lc, cteroot->parse->cteList)
		{
			CommonTableExpr *cte = lfirst_node(CommonTableExpr, lc);

			if (strcmp(cte->ctename, rte->ctename) == 0)
				break;
			ndx++;
		}
		if (lc == NULL || ndx >= list_length(cteroot->cte_plan_ids))
			return NULL;

		plan_id = list_nth_int(cteroot->cte_plan_ids, ndx);
		if (plan_id <= 0 || plan_id > list_length(root->glob->subroots))
			return NULL;

		return (PlannerInfo *) list_nth(root->glob->subroots, plan_id - 1);
	}

	return NULL;
}

/*
 * Estimate the number of distinct values of an expression, looking through
 * grouped subqueries and CTEs.
 *
 * Up to PostgreSQL 18, examine_simple_variable() follows a Var into a
 * subquery or a non-recursive CTE, but stops at a GROUP BY or DISTINCT unless
 * the column is the only grouping column: frequencies, MCVs and histograms of
 * a grouping column do not survive grouping. The set of its values does, though. A plain column of a
 * subquery output, grouped or not, can only carry values of the column it is
 * taken from, so the number of distinct values of that column is an upper
 * bound for it. That is exactly what Memoize costing needs, and it is what
 * makes a cache keyed on, say, a state column of a grouped CTE look as good as
 * it is.
 *
 * Returns -1 if the expression cannot be traced to a column with statistics.
 */
static double
ndistinct_through_subqueries(PlannerInfo *root, Node *expr, int depth)
{
	Var		   *var;
	PlannerInfo *subroot;
	Query	   *subquery;
	TargetEntry *ste;
	RelOptInfo *rel;
	VariableStatData vardata;
	double		nd;
	bool		isdefault;

	while (expr && IsA(expr, RelabelType))
		expr = (Node *) ((RelabelType *) expr)->arg;

	/* Recursion depth is bounded by query nesting; this is just a guard */
	if (depth > 16 || expr == NULL || !IsA(expr, Var))
		return -1;

	var = (Var *) expr;
	if (var->varlevelsup != 0 || var->varattno <= 0 ||
		var->varno < 1 || var->varno >= root->simple_rel_array_size)
		return -1;

	subroot = subquery_subroot(root, var);
	if (subroot == NULL)
		return -1;

	subquery = subroot->parse;
	if (subquery->setOperations || subquery->groupingSets)
		return -1;

	ste = get_tle_by_resno(subquery->returningList ?
						   subquery->returningList : subquery->targetList,
						   var->varattno);
	if (ste == NULL || ste->resjunk)
		return -1;

	examine_variable(subroot, (Node *) ste->expr, 0, &vardata);
	nd = get_variable_numdistinct(&vardata, &isdefault);
	ReleaseVariableStats(vardata);

	if (isdefault)
		nd = ndistinct_through_subqueries(subroot, (Node *) ste->expr, depth + 1);
	if (nd <= 0)
		return -1;

	/* The subquery cannot return more distinct values than rows */
	rel = root->simple_rel_array[var->varno];
	if (rel != NULL && rel->tuples > 0)
		nd = Min(nd, rel->tuples);

	return nd;
}

/*
 * The number of distinct combinations of the given expressions when the core
 * estimator had no statistics for some of them, or -1. Each expression is
 * estimated on its own, the result is their product.
 */
static double
ndistinct_fallback(PlannerInfo *root, List *exprs)
{
	ListCell   *lc;
	double		result = 1.0;

	foreach(lc, exprs)
	{
		Node	   *expr = (Node *) lfirst(lc);
		VariableStatData vardata;
		double		nd;
		bool		isdefault;

		examine_variable(root, expr, 0, &vardata);
		nd = get_variable_numdistinct(&vardata, &isdefault);
		ReleaseVariableStats(vardata);

		if (isdefault)
			nd = ndistinct_through_subqueries(root, expr, 0);
		if (nd <= 0)
			return -1;

		result *= nd;
	}

	return result;
}

/*
 * cost_memoize_rescan
 *	  Determines the estimated cost of rescanning a Memoize node.
 *
 * In order to estimate this, we must gain knowledge of how often we expect to
 * be called and how many distinct sets of parameters we are likely to be
 * called with. If we expect a good cache hit ratio, then we can set our
 * costs to account for that hit ratio, plus a little bit of cost for the
 * caching itself.  Caching will not work out well if we expect to be called
 * with too many distinct parameter values.  The worst-case here is that we
 * never see any parameter value twice, in which case we'd never get a cache
 * hit and caching would be a complete waste of effort.
 */
static void
cost_memoize_rescan(PlannerInfo *root, MemoizePath *mpath,
					List *exprs,
					Cost *rescan_startup_cost, Cost *rescan_total_cost)
{
	EstimationInfo estinfo;
	ListCell   *lc;
	Cost		input_startup_cost = mpath->subpath->startup_cost;
	Cost		input_total_cost = mpath->subpath->total_cost;
	double		tuples = mpath->subpath->rows;
	double		calls = MEMOIZE_EST_CALLS(mpath);
	int			width = mpath->subpath->pathtarget->width;

	double		hash_mem_bytes;
	double		est_entry_bytes;
	double		est_cache_entries;
	double		ndistinct = 0;
	double		evict_ratio;
	double		hit_ratio;
	Cost		startup_cost;
	Cost		total_cost;

	/* available cache space */
	hash_mem_bytes = get_hash_memory_limit();

	/*
	 * Set the number of bytes each cache entry should consume in the cache.
	 * To provide us with better estimations on how many cache entries we can
	 * store at once, we make a call to the executor here to ask it what
	 * memory overheads there are for a single cache entry.
	 */
	est_entry_bytes = relation_byte_size(tuples, width) +
		ExecEstimateCacheEntryOverheadBytes(tuples);

	/* include the estimated width for the cache keys */
	foreach(lc, mpath->param_exprs)
		est_entry_bytes += get_expr_width((Node *) lfirst(lc));

	/* estimate on the upper limit of cache entries we can hold at once */
	est_cache_entries = floor(hash_mem_bytes / est_entry_bytes);

	/* estimate on the distinct number of parameter values */
	ndistinct = estimate_num_groups(root, exprs, calls, NULL,
									&estinfo);

	/*
	 * Core assumes every call brings a new key when the number of distinct
	 * keys is unknown. Before giving up the same way, try to trace the keys
	 * to columns with statistics through grouped subqueries and CTEs: a
	 * correlated subquery is often keyed on a column of a grouped CTE.
	 */
	if ((estinfo.flags & SELFLAG_USED_DEFAULT) != 0)
	{
		double		nd = ndistinct_fallback(root, exprs);

		elog(DEBUG5, "SubPlan Memoization: no statistics for the cache key, traced ndistinct = %.0f, calls = %.0f",
			 nd, calls);
		ndistinct = (nd > 0) ? Max(Min(nd, calls), 1.0) : calls;
	}

	/*
	 * Since we've already estimated the maximum number of entries we can
	 * store at once and know the estimated number of distinct values we'll be
	 * called with, we'll take this opportunity to set the path's est_entries.
	 * This will ultimately determine the hash table size that the executor
	 * will use.  If we leave this at zero, the executor will just choose the
	 * size itself.  Really this is not the right place to do this, but it's
	 * convenient since everything is already calculated.
	 */
	mpath->est_entries = Min(Min(ndistinct, est_cache_entries),
							 PG_UINT32_MAX);

	/*
	 * When the number of distinct parameter values is above the amount we can
	 * store in the cache, then we'll have to evict some entries from the
	 * cache.  This is not free. Here we estimate how often we'll incur the
	 * cost of that eviction.
	 */
	evict_ratio = 1.0 - Min(est_cache_entries, ndistinct) / ndistinct;

	/*
	 * In order to estimate how costly a single scan will be, we need to
	 * attempt to estimate what the cache hit ratio will be.  To do that we
	 * must look at how many scans are estimated in total for this node and
	 * how many of those scans we expect to get a cache hit.
	 */
	hit_ratio = ((calls - ndistinct) / calls) *
		(est_cache_entries / Max(ndistinct, est_cache_entries));

	Assert(hit_ratio >= 0 && hit_ratio <= 1.0);

	/*
	 * Set the total_cost accounting for the expected cache hit ratio.  We
	 * also add on a cpu_operator_cost to account for a cache lookup. This
	 * will happen regardless of whether it's a cache hit or not.
	 */
	total_cost = input_total_cost * (1.0 - hit_ratio) + cpu_operator_cost;

	/* Now adjust the total cost to account for cache evictions */

	/* Charge a cpu_tuple_cost for evicting the actual cache entry */
	total_cost += cpu_tuple_cost * evict_ratio;

	/*
	 * Charge a 10th of cpu_operator_cost to evict every tuple in that entry.
	 * The per-tuple eviction is really just a pfree, so charging a whole
	 * cpu_operator_cost seems a little excessive.
	 */
	total_cost += cpu_operator_cost / 10.0 * evict_ratio * tuples;

	/*
	 * Now adjust for storing things in the cache, since that's not free
	 * either.  Everything must go in the cache.  We don't proportion this
	 * over any ratio, just apply it once for the scan.  We charge a
	 * cpu_tuple_cost for the creation of the cache entry and also a
	 * cpu_operator_cost for each tuple we expect to cache.
	 */
	total_cost += cpu_tuple_cost + cpu_operator_cost * tuples;

	/*
	 * Getting the first row must be also be proportioned according to the
	 * expected cache hit ratio.
	 */
	startup_cost = input_startup_cost * (1.0 - hit_ratio);

	/*
	 * Additionally we charge a cpu_tuple_cost to account for cache lookups,
	 * which we'll do regardless of whether it was a cache hit or not.
	 */
	startup_cost += cpu_tuple_cost;

	*rescan_startup_cost = startup_cost;
	*rescan_total_cost = total_cost;
}

/*
 * paraminfo_get_equal_hashops
 *		Work out the cache-key expressions and per-key hash equality operators a
 *		Memoize node needs for the given correlation parameters.
 *
 * On success returns true with the usable cache keys in *param_exprs, their
 * equality operators in *operators, and *binary_mode set. Returns false - the
 * subplan then can't be memoized - if any key contains a volatile function or
 * its type lacks a hash proc / equality operator. Simplified from the core
 * MemoizePath code; revisit if that code changes.
 */
static bool
paraminfo_get_equal_hashops(List *ph_lateral_vars, List **param_exprs,
							List **operators, bool *binary_mode)

{
	ListCell   *lc;

	*param_exprs = NIL;
	*operators = NIL;
	*binary_mode = false;

	foreach(lc, ph_lateral_vars)
	{
		Node	   *expr = (Node *) lfirst(lc);
		TypeCacheEntry *typentry;

		/* Reject if there are any volatile functions in lateral vars */
		if (contain_volatile_functions(expr))
		{
			list_free(*operators);
			list_free(*param_exprs);
			return false;
		}

		typentry = lookup_type_cache(exprType(expr),
									 TYPECACHE_HASH_PROC | TYPECACHE_EQ_OPR);

		/* can't use memoize without a valid hash proc and equals operator */
		if (!OidIsValid(typentry->hash_proc) || !OidIsValid(typentry->eq_opr))
		{
			list_free(*operators);
			list_free(*param_exprs);
			return false;
		}

		*operators = lappend_oid(*operators, typentry->eq_opr);
		*param_exprs = lappend(*param_exprs, expr);

		*binary_mode = true;
	}

	/* We're okay to use memoize */
	return true;
}

/*
 * Recursively pass through the root's subqueries and detect grouping set.
 * If it is found, imemdiately return.
 */
static bool
contains_grouping_sets(const PlannerInfo *root)
{
	int i;

	if (root->parse->groupingSets != NIL)
		return true;

	for (i = 1; i < root->simple_rel_array_size; i++)
	{
		RelOptInfo *rel = root->simple_rel_array[i];

		if (!rel || rel->rtekind != RTE_SUBQUERY || rel->subroot == NULL)
			continue;

		if (contains_grouping_sets(rel->subroot))
			return true;
	}

	return false;
}

/*
 * subplan_costs
 *		The costs core would give 'splan' if each of its calls ran 'plan' at
 *		'run_startup' / 'run_total'.
 *
 * Memoize and KeyedLookup replace the plan of a SubPlan, and what one call
 * costs then is no longer what the plan's own cost fields say: a Memoize
 * rescan is mostly a cache hit, a KeyedLookup call runs only the upper part
 * over the rows of one key. The caller works out the cost of one call; this
 * wraps it the way cost_subplan() wraps a plain plan - the test expression,
 * the fraction of the rows an EXISTS / ANY / ALL needs - so the result can be
 * compared with the SubPlan's own costs.
 *
 * The SubPlan's cost fields themselves stay as build_subplan() set them, for
 * the plan it had then. equal() compares them, and copies of the node live
 * where the walk doesn't reach - in the pathkeys of a sort by the SubPlan's
 * result, for one - so a copy with new costs would no longer match its twins
 * when create_plan() looks for a sort key in the target list.
 */
void
subplan_costs(SubPlan *splan, Plan *plan, Cost run_startup, Cost run_total,
			  Cost *startup_cost, Cost *per_call_cost)
{
	SubPlan		tmp_splan;
	Plan		tmp_plan;

	/*
	 * cost_subplan() reads the costs, row count, disabled-node count and node
	 * tag of the plan, and the shape of the SubPlan. Work on copies so neither
	 * changes.
	 */
	memcpy(&tmp_splan, splan, sizeof(SubPlan));
	memcpy(&tmp_plan, plan, sizeof(Plan));
	tmp_plan.startup_cost = run_startup;
	tmp_plan.total_cost = Max(run_total, run_startup);

	cost_subplan(NULL, &tmp_splan, &tmp_plan);

	*startup_cost = tmp_splan.startup_cost;
	*per_call_cost = tmp_splan.per_call_cost;
}

/*
 * A Memoize on top of a SubPlan's plan, costed but not built yet.
 *
 * cost		what the SubPlan would cost over all its calls with it, in the
 *			units memoize_subplan() has always compared with the plain
 *			SubPlan.
 */
typedef struct MemoizeCandidate
{
	MemoizePath *mpath;
	PlannerInfo *subroot;
	RelOptInfo *final_rel;
	Path	   *subpath;
	Cost		cost;
}			MemoizeCandidate;

/*
 * Check whether a Memoize may go on top of the SubPlan's plan, and if so build
 * its path and cost it. Returns false if it may not.
 */
static bool
memoize_subplan_prepare(PathWalkerCtx *ctx, SubPlan *splan,
						MemoizeCandidate *mc)
{
	MemoizePath *mpath;
	PlannerInfo *root = ctx->root;
	PlannerInfo *subroot;
	Path	   *subpath;
	List	   *param_exprs = NIL;
	List	   *hash_operators = NIL;
	bool		binary_mode = false;
	ListCell   *lc1,
			   *lc2;
	List	   *params = NIL;
	PlannerInfo *proot;
	RelOptInfo *final_rel;
	Cost		rescan_startup_cost;
	Cost		rescan_total_cost;

	subroot = list_nth(root->glob->subroots, splan->plan_id - 1);
	final_rel = fetch_upper_rel(subroot, UPPERREL_FINAL, NULL);
	subpath = final_rel->cheapest_total_path;

	/*
	 * Our implementation has a fundamental flaw: a plan creation may cause
	 * some changes in the root fields. Repeated calls may cause
	 * inconsistency.
	 * For now, we detected only one issue: minmax aggregates add InitPlan
	 * into the root->glob lists.
	 * Having no idea how to design it as an extension without repeating
	 * plan creation, I just skip the memoisation of such plans. We need to
	 * execute create_plan beforehand because the Memoize node should be
	 * estimated and inserted when the upper plan is already at the end of
	 * planning. It might be designed through the AlternativeSubplan
	 * machinery, but setrefs will access statistical slots in this case.
	 */
	if (subroot->minmax_aggs != NIL)
		return false;

	if (IsA(subpath, MemoizePath))
		/* We have already planned it and decided to insert Memoize, skip */
		return false;

	/*
	 * Limit the feature a little bit: Allow references to the imemdiate
	 * parent only. It simplifies the code drastically and may be OK as a
	 * first approximation.
	 */

	if (splan->args == NIL)
		return false;

	/*
	 * Pass through the parent root tree and detect any references to
	 * upper query levels, higher than immediate parent.
	 */
	for (proot = subroot->parent_root; proot != NULL;
		 proot = proot->parent_root)
	{
		if (proot->plan_params != NIL)
			return false;
	}

	/*
	 * Don't memoize subplan if it (or its subqueries) contain grouping sets
	 * They affect PlannerInfo::grouping_map field during the plan creation
	 * and may cause issues.
	 */
	if (contains_grouping_sets(subroot))
		return false;

	/*
	 * Don't memoize a subplan whose tree contains volatile functions. A
	 * cache hit serves a stored result on a repeated key instead of
	 * re-executing, which would reduce the number of evaluations a volatile
	 * function is entitled to (e.g. random(), nextval(), clock_timestamp()),
	 * changing results and suppressing side effects. This mirrors the guard
	 * in core's get_memoize_path(); checking the whole subquery covers its
	 * target list, quals and any joins below it.
	 */
	if (contain_volatile_functions((Node *) subroot->parse))
		return false;

	/*
	 * Convert references to immediate parent already materialised in the
	 * SubPlan structure into a parameters list.
	 */
	forboth(lc1, splan->args, lc2, splan->parParam)
	{
		Param	   *param;
		Node	   *arg = (Node *) lfirst(lc1);

		param = makeNode(Param);
		param->paramkind = PARAM_EXEC;
		param->paramid = lfirst_int(lc2);
		param->paramtype = exprType(arg);
		param->paramtypmod = exprTypmod(arg);
		param->paramcollid = exprCollation(arg);
		param->location = exprLocation(arg);
		params = lappend(params, param);
	}

	if (!paraminfo_get_equal_hashops(params, &param_exprs,
									 &hash_operators, &binary_mode))
		return false;

	/*
	 * Build a memoized path and cost it.
	 *
	 * An EXISTS subplan is executed only until its first row. Memoize marks
	 * a cache entry complete when the subplan runs to the end, so a key that
	 * has rows would never get a complete entry and every call with it would
	 * be a miss: only the keys with no rows would be cached. In single-row
	 * mode the entry is complete after its first row, which is all that
	 * EXISTS reads.
	 */
	mpath = create_memoize_path(subroot, subpath->parent, subpath,
								param_exprs, hash_operators,
								splan->subLinkType == EXISTS_SUBLINK,
								binary_mode, ctx->calls);

	cost_memoize_rescan(subroot->parent_root, mpath, splan->args,
						&rescan_startup_cost, &rescan_total_cost);

	mc->mpath = mpath;
	mc->subroot = subroot;
	mc->final_rel = final_rel;
	mc->subpath = subpath;
	mc->cost = rescan_startup_cost + ctx->calls * rescan_total_cost;

	elog(DEBUG5, "SubPlan Memoization costing: calls = %.0lf, current cost: %.4lf, memoized cost: %.4lf",
		 MEMOIZE_EST_CALLS(mpath),
		 splan->startup_cost + ctx->calls * splan->per_call_cost, mc->cost);

	return true;
}

/* Turn a Memoize candidate into a plan and make it the SubPlan's plan */
static void
memoize_subplan_install(PathWalkerCtx *ctx, SubPlan *splan,
						MemoizeCandidate *mc)
{
	PlannerInfo *subroot = mc->subroot;
	List	   *saved_minmax_aggs;
	Plan	   *plan;
	ListCell   *lc;

	saved_minmax_aggs = subroot->minmax_aggs;
	subroot->minmax_aggs = NIL;
	subroot->grouping_map = NULL;

	plan = create_plan(subroot, (Path *) mc->mpath);

	/* TODO: cover by assertion checking */
	if (list_difference_ptr(saved_minmax_aggs, subroot->minmax_aggs) != NIL)
		elog(PANIC, "Planning with memoization of the subplan does not correspond the original one");

	/*
	 * To be consistent, replace path and plan nodes in the
	 * subplan-related lists. Free previous data to nuke any possibly lost
	 * references.
	 */
	lc = list_nth_cell(ctx->root->glob->subplans, splan->plan_id - 1);
	pfree(lc->ptr_value);
	lc->ptr_value = plan;

	mc->final_rel->cheapest_total_path = mc->subpath;
#if PG_VERSION_NUM >= 170000
	lc = list_nth_cell(ctx->root->glob->subpaths, splan->plan_id - 1);
	lc->ptr_value = mc->mpath;
#endif
}

/*
 * Does Memoize beat the plain SubPlan? Always, if forced. The plain cost is
 * the one setrefs.c gives an AlternativeSubPlan member.
 */
static bool
memoize_wins(PathWalkerCtx *ctx, SubPlan *splan, MemoizeCandidate *mc)
{
	return force_memoize_subplan ||
		mc->cost < splan->startup_cost + ctx->calls * splan->per_call_cost;
}

/*
 * Try to insert Memoize on top of the SubPlan's plan. Returns true if it was
 * inserted.
 */
static bool
memoize_subplan(PathWalkerCtx *ctx, SubPlan *splan)
{
	MemoizeCandidate mc;

	if (!memoize_subplan_prepare(ctx, splan, &mc) ||
		!memoize_wins(ctx, splan, &mc))
		return false;

	memoize_subplan_install(ctx, splan, &mc);
	return true;
}

/*
 * Choose the strategy for a SubPlan whose plan wasn't replaced yet.
 *
 * With pg_middleout.force_keyed_lookup the order is fixed: Memoize, costed or
 * forced, goes first, and KeyedLookup takes what it left, without costing.
 *
 * Otherwise every applicable strategy is costed over the SubPlan's estimated
 * calls: the plain SubPlan, Memoize as memoize_subplan() costs it, and
 * KeyedLookup, which has to beat the cheaper of the two by
 * pg_middleout.keyed_lookup_margin times. A forced Memoize is not compared
 * with anything. Below a Gather, KeyedLookup is not considered: every
 * participant would build a table of its own, and the costing doesn't know.
 * (Core doesn't put a correlated SubPlan there as of PostgreSQL 19 - its plan
 * uses the parent's Params, which makes it parallel-restricted - but nothing
 * here relies on that.)
 */
static void
choose_subplan_strategy(PathWalkerCtx *ctx, SubPlan *splan)
{
	MemoizeCandidate mc;
	bool		memoize_applicable;
	Cost		rival_cost;

	if (keyed_lookup_forced())
	{
		if (ctx->memoize && memoize_subplan(ctx, splan))
			return;
		(void) keyed_lookup_subplan(ctx->root, splan, ctx->calls, -1.0);
		return;
	}

	memoize_applicable = ctx->memoize &&
		memoize_subplan_prepare(ctx, splan, &mc);

	if (!keyed_lookup_enabled() || ctx->parallel ||
		(memoize_applicable && force_memoize_subplan))
	{
		if (memoize_applicable && memoize_wins(ctx, splan, &mc))
			memoize_subplan_install(ctx, splan, &mc);
		return;
	}

	rival_cost = splan->startup_cost + ctx->calls * splan->per_call_cost;
	if (memoize_applicable)
		rival_cost = Min(rival_cost, mc.cost);

	if (keyed_lookup_subplan(ctx->root, splan, ctx->calls, rival_cost))
		return;

	if (memoize_applicable && memoize_wins(ctx, splan, &mc))
		memoize_subplan_install(ctx, splan, &mc);
}

/*
 * Detect a SubPlan node and choose a strategy for it: the plain SubPlan,
 * Memoize or KeyedLookup.
 *
 * NOTE: We intentionally don't walk recursively into the SubPlan's plan tree
 * because we have simplified the feature by referencing only the immediate
 * parent.
 *
 * We don't replace the SubPlan node itself. Instead, once we decide a subplan
 * is worth memoising, we swap the plan it points to (via plan_id) in the
 * global subplans/subpaths lists for a Memoize-topped plan. The SubPlan node
 * in the expression tree is left untouched, so this can be a read-only walker
 * rather than a mutator. (KeyedLookup also replaces the subroots entry: its
 * plan comes from a rewritten query.)
 */
static bool
memoize_subplan_walker(Node *node, void *context)
{
	if (node == NULL)
		return false;

	if (IsA(node, SubPlan))
	{
		SubPlan    *splan = (SubPlan *) node;
		PathWalkerCtx *ctx = (PathWalkerCtx *) context;
		Plan	   *plan = list_nth(ctx->root->glob->subplans,
									splan->plan_id - 1);

		/* Already served by Memoize or KeyedLookup since an earlier visit */
		if (IsA(plan, Memoize) || keyed_lookup_done(splan))
			return false;

		choose_subplan_strategy(ctx, splan);

		/* Let's check next subplan */
		return false;
	}
	else if (IsA(node, Query))
		Assert(0);
	else if (IsA(node, Aggref))
	{
		PathWalkerCtx *ctx = (PathWalkerCtx *) context;
		Aggref	   *aggref = (Aggref *) node;
		double		saved_calls = ctx->calls;
		bool		result;

		/*
		 * The arguments of an aggregate are evaluated by its Agg node, once
		 * per input row; the direct arguments of an ordered-set aggregate
		 * once per group, when the group is finalized. Above the Agg, the
		 * Aggref only stands for the result: leave what is inside to the
		 * visit of the Agg node.
		 */
		if (ctx->agg_input_calls <= 0)
			return false;

		ctx->calls = ctx->agg_output_calls;
		result = memoize_subplan_walker((Node *) aggref->aggdirectargs, context);
		ctx->calls = ctx->agg_input_calls;
		if (!result)
			result = memoize_subplan_walker((Node *) aggref->args, context) ||
				memoize_subplan_walker((Node *) aggref->aggorder, context) ||
				memoize_subplan_walker((Node *) aggref->aggdistinct, context) ||
				memoize_subplan_walker((Node *) aggref->aggfilter, context);
		ctx->calls = saved_calls;
		return result;
	}
	else if (IsA(node, RestrictInfo))
	{
		RestrictInfo *rinfo = (RestrictInfo *) node;

		return memoize_subplan_walker((Node *) rinfo->clause, context);
	}

	return expression_tree_walker(node, memoize_subplan_walker, context);
}

/*
 * probe_quals
 *		Hand each qual of a path node to memoize_subplan_walker(), with the
 *		number of times a SubPlan in that qual is expected to run.
 *
 * 'rows' is the node's output row count per execution and 'max_input' the
 * most rows it can examine per execution (0 if unknown). The planner orders
 * quals by cost, so a qual holding a correlated SubPlan is evaluated last:
 * it sees the rows that pass it divided by its own selectivity, but never
 * more than the node can examine.
 *
 * 'filtered_rel' is the base rel when 'quals' are its own restrictions. The
 * cache keys are then often columns of that rel, and estimate_num_groups()
 * clamps their number of distinct values to rel->rows - the rows that pass
 * all restrictions, including the one holding the SubPlan. But the SubPlan
 * runs before that restriction filters anything out, so for the estimate
 * rel->rows is temporarily raised to the number of rows the SubPlan sees.
 */
static void
probe_quals(PathWalkerCtx *ctx, List *quals, double rows, double max_input,
			RelOptInfo *filtered_rel)
{
	ListCell   *lc;

	foreach(lc, quals)
	{
		Node	   *qual = (Node *) lfirst(lc);
		Node	   *clause = qual;
		Selectivity sel;
		double		calls;

		if (IsA(clause, RestrictInfo))
			clause = (Node *) ((RestrictInfo *) clause)->clause;

		/* Selectivity estimation is not free: do it only for SubPlans */
		if (!contain_subplans(clause))
			continue;

		sel = clause_selectivity(ctx->root, qual, 0, JOIN_INNER, NULL);
		calls = rows / Max(sel, 1.0e-10);
		if (max_input > 0)
			calls = Min(calls, max_input);
		ctx->calls = clamp_row_est(calls * ctx->loops);

		if (filtered_rel != NULL)
		{
			double		saved_rows = filtered_rel->rows;

			filtered_rel->rows = Max(saved_rows, clamp_row_est(calls));
			memoize_subplan_walker(qual, ctx);
			filtered_rel->rows = saved_rows;
		}
		else
			memoize_subplan_walker(qual, ctx);
	}
}

/*
 * Probe only the arguments of the aggregates in an expression; see
 * subplan_hunter_path_walker().
 */
static bool
aggref_args_walker(Node *node, void *context)
{
	if (node == NULL)
		return false;
	if (IsA(node, Aggref))
		return memoize_subplan_walker(node, context);
	return expression_tree_walker(node, aggref_args_walker, context);
}

/*
 * subplan_hunter_path_walker
 *		Walk the chosen path tree and hand each node's SubPlan-bearing
 *		expressions to memoize_subplan_walker().
 *
 * For every node it probes that node's own clause-bearing fields - the
 * pathtarget for any node, plus base / parameterised / join quals and agg
 * quals according to the path type - setting ctx->calls to the number of
 * times a SubPlan found there runs. Then it recurses into the children,
 * maintaining ctx->loops on the way down.
 */
static bool
subplan_hunter_path_walker(Node *node, void *context)
{
	Path	   *pathnode = (Path *) node;
	PathWalkerCtx *ctx = (PathWalkerCtx *) context;
	double		saved_loops;
	bool		saved_parallel;
	bool		result;

	if (node == NULL)
		return false;

	/*
	 * The arguments and FILTER of an aggregate are evaluated for every input
	 * row of the node, not for every row it emits: a SubPlan in
	 * sum((SELECT ...)) runs once per row below the Aggregate. The direct
	 * arguments of an ordered-set aggregate run once per group.
	 */
	ctx->agg_input_calls = 0.0;
	ctx->agg_output_calls = 0.0;
	if (IsA(pathnode, AggPath))
	{
		AggPath    *apath = (AggPath *) pathnode;

		ctx->agg_input_calls = clamp_row_est(apath->subpath->rows * ctx->loops);
		/* Groups are finalized before HAVING filters them */
		ctx->agg_output_calls = clamp_row_est(apath->numGroups * ctx->loops);
	}
	else if (IsA(pathnode, GroupingSetsPath))
	{
		GroupingSetsPath *gpath = (GroupingSetsPath *) pathnode;
		double		groups = 0.0;
		ListCell   *lc;

		foreach(lc, gpath->rollups)
			groups += ((RollupData *) lfirst(lc))->numGroups;
		ctx->agg_input_calls = clamp_row_est(gpath->subpath->rows * ctx->loops);
		ctx->agg_output_calls = clamp_row_est(groups * ctx->loops);
	}

	/*
	 * Every path carries a pathtarget whose expressions may hold a SubPlan -
	 * most notably a scalar subquery in the target list, which is attached to
	 * a ProjectionPath sitting above joins. Probe it for any path type, in one
	 * place. The same PathTarget is frequently shared (a path and its parent,
	 * or a base rel's reltarget across all of its scan paths), so remember the
	 * ones we've already handled and skip them on a second visit. We walk the
	 * tree top-down, so a shared target is processed at the upper node, whose
	 * row estimate is the right call count for a target-list subplan: it is
	 * evaluated once per row emitted.
	 */
	if (pathnode->pathtarget != NULL &&
		!list_member_ptr(ctx->visited_targets, pathnode->pathtarget))
	{
		ctx->visited_targets = lappend(ctx->visited_targets,
									   pathnode->pathtarget);
		ctx->calls = clamp_row_est(pathnode->rows * ctx->loops);
		memoize_subplan_walker((Node *) pathnode->pathtarget->exprs, context);
	}
	else if (pathnode->pathtarget != NULL && ctx->agg_input_calls > 0)
	{
		/*
		 * An Agg node sharing its target with a node above: the visit there
		 * skipped the arguments of the aggregates, which run here.
		 */
		aggref_args_walker((Node *) pathnode->pathtarget->exprs, context);
	}

	switch (nodeTag(pathnode))
	{
		/*
		 * Base-relation scans. Their filter quals (including a correlated
		 * SubPlan in WHERE) live in the rel's baserestrictinfo, regardless of
		 * the scan method - so probe it for every scan tag, not just plain and
		 * bitmap-heap scans. For index scans this is also the correct place:
		 * create_plan builds the index-scan filter from baserestrictinfo, and
		 * the IndexOptInfo->indrestrictinfo list is shared by every candidate
		 * IndexPath on that index, so mutating it would be a cross-path side
		 * effect.
		 *
		 * A parameterised scan also enforces the join clauses moved into it
		 * (ppi_clauses): create_scan_plan adds them to its quals. A SubPlan
		 * comparing a column of this rel with a subquery correlated to the
		 * outer side lands there, and not in any join's joinrestrictinfo.
		 */
		case T_Path:
		case T_BitmapHeapPath:
		case T_IndexPath:
		case T_TidPath:
		case T_TidRangePath:
		case T_ForeignPath:
		case T_CustomPath:
		case T_SubqueryScanPath:
			probe_quals(ctx, pathnode->parent->baserestrictinfo,
						pathnode->rows, pathnode->parent->tuples,
						pathnode->param_info == NULL ? pathnode->parent : NULL);
			if (pathnode->param_info != NULL)
				probe_quals(ctx, pathnode->param_info->ppi_clauses,
							pathnode->rows, pathnode->parent->tuples, NULL);
			break;
		case T_NestPath:
		case T_HashPath:
		case T_MergePath:
			{
				JoinPath   *path = (JoinPath *) node;

				probe_quals(ctx, path->joinrestrictinfo, pathnode->rows,
							path->outerjoinpath->rows *
							path->innerjoinpath->rows, NULL);
				break;
			}
		case T_GroupPath:
			{
				GroupPath  *path = (GroupPath *) node;

				probe_quals(ctx, path->qual, pathnode->rows,
							path->subpath->rows, NULL);

				/* XXX: Do we need to pass throughout the grouping clauses? */

				break;
			}
		case T_AggPath:
			{
				AggPath    *path = (AggPath *) node;

				probe_quals(ctx, path->qual, pathnode->rows,
							path->subpath->rows, NULL);

				/* XXX: Do we need to pass throughout the grouping clauses? */

				break;
			}
		default:
			break;
	}

	/*
	 * Children that run more than once per execution of this node. The inner
	 * side of a Nested Loop is rescanned for every outer row, unless it is
	 * materialised. A partial path below Gather has per-worker row estimates,
	 * so scale them back by the parallel divisor.
	 */
	saved_loops = ctx->loops;
	switch (nodeTag(pathnode))
	{
		case T_NestPath:
			{
				JoinPath   *path = (JoinPath *) node;

				result = subplan_hunter_path_walker((Node *) path->outerjoinpath,
													context);
				if (!result)
				{
					if (!IsA(path->innerjoinpath, MaterialPath))
						ctx->loops *= path->outerjoinpath->rows;
					result = subplan_hunter_path_walker((Node *) path->innerjoinpath,
														context);
				}
				ctx->loops = saved_loops;
				return result;
			}
		case T_GatherPath:
		case T_GatherMergePath:
			{
				Path	   *subpath = IsA(pathnode, GatherPath) ?
					((GatherPath *) node)->subpath :
					((GatherMergePath *) node)->subpath;

				saved_parallel = ctx->parallel;
				ctx->loops *= pathnode->rows / Max(subpath->rows, 1.0);
				ctx->parallel = true;
				result = subplan_hunter_path_walker((Node *) subpath, context);
				ctx->loops = saved_loops;
				ctx->parallel = saved_parallel;
				return result;
			}
		default:
			break;
	}

	return path_tree_walker(node, subplan_hunter_path_walker, context);
}

/*
 * It would be ideal to pass the path tree only once when this hooks is called
 * at the top query level. But in this case parameters detection procedure seems
 * much more complicated. May we implement it in the future?
 */
static void
upper_paths_hook(PlannerInfo *root, UpperRelationKind stage,
				 RelOptInfo *input_rel, RelOptInfo *output_rel, void *extra)
{
	PathWalkerCtx ctx;
	bool		memoize = enable_memoize && enable_memoize_subplan;

	if (upper_paths_hook_next)
		(*upper_paths_hook_next) (root, stage,
								  input_rel, output_rel, extra);

	/*
	 * No need to do anything if neither memoisation (disabled in the core or
	 * in the extension) nor KeyedLookup is enabled, or we just don't have any
	 * SubLinks there.
	 */
	if (stage != UPPERREL_FINAL || !root->parse->hasSubLinks ||
		(!memoize && !keyed_lookup_enabled()))
		return;

	/* Now, do our job */
	set_cheapest(output_rel);

	ctx.root = root;
	ctx.calls = 1.0;
	ctx.loops = 1.0;
	ctx.visited_targets = NIL;
	ctx.memoize = memoize;
	ctx.agg_input_calls = 0.0;
	ctx.agg_output_calls = 0.0;
	ctx.parallel = false;
	subplan_hunter_path_walker((Node *) output_rel->cheapest_total_path,
							   (void *) &ctx);
}

/*
 * _PG_init
 *		Module load callback: define the extension's GUCs and install the
 *		create_upper_paths_hook that drives the memoisation pass.
 */
void
_PG_init(void)
{
	DefineCustomBoolVariable(EXTENSION_NAME ".memoize_subplan",
							 "Enable/disable caching results of correlated subplans",
							 "It is similar to how NestLoop JOIN caches its inner to avoid unnecessary rescanning",
							 &enable_memoize_subplan,
							 true,
							 PGC_USERSET,
							 0,
							 NULL,
							 NULL,
							 NULL);

	/*
	 * Memoization seems too complicated. It needs a lot of testing for
	 * multiple corner cases. To simplify the process invent a GUC which will
	 * insert the node into any possible SubPlan. So, make it disabled by
	 * default and allow only DBA to enable it.
	 */
	DefineCustomBoolVariable(EXTENSION_NAME ".force_memoize_subplan",
							 "Force insertion of a Memoize node into correlated SubPlan",
							 "Ignore costing. It is needed mostly for debugging",
							 &force_memoize_subplan,
							 false,
							 PGC_SUSET,
							 0,
							 NULL,
							 NULL,
							 NULL);

	keyed_lookup_init();

	MarkGUCPrefixReserved(EXTENSION_NAME);

	upper_paths_hook_next = create_upper_paths_hook;
	create_upper_paths_hook = upper_paths_hook;
}
