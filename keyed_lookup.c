/*--------------------------------------------------------------------------------
 * keyed_lookup.c
 *		Serve a correlated SubPlan from a hash table built in one pass.
 *
 * A correlated SubPlan re-executes its plan for every outer row, and when the
 * correlation is an equality on a column without an index, every execution
 * scans the inner relation again. If the correlation is a set of equalities
 * "inner_expr = outer_column" in the top WHERE of the subquery, the scan/join
 * part of the subquery can be computed once for all keys and hashed by the
 * inner expressions. Everything above it - aggregation, HAVING, DISTINCT,
 * window functions, ORDER BY, LIMIT and the target list - still runs on every
 * call, over the rows of the requested key only, exactly as in the correlated
 * plan.
 *
 * To get there, the subquery
 *
 *		SELECT <upper part> FROM <from> WHERE <rest> AND inner = outer
 *
 * is rewritten as
 *
 *		SELECT <upper part, over s>
 *		FROM (SELECT <columns the upper part needs>, inner AS kl_key1
 *			  FROM <from> WHERE <rest> OFFSET 0) s
 *		WHERE s.kl_key1 = $outer
 *
 * and planned again as the new plan of the same SubPlan. OFFSET 0 keeps the
 * planner from pulling s up or pushing the correlation clause down into it,
 * so the plan has a Subquery Scan on s filtered by the parameter. That scan is
 * then replaced with
 *
 *		Custom Scan (KeyedLookup)
 *		  ->  <plan of s>		executed once, rows hashed by kl_key1
 *
 * which on each rescan returns the rows of s whose key equals the parameter.
 * Because the upper part only sees the rows of the requested key, aggregates
 * over an empty input (the COUNT bug), errors raised by the target list and
 * aggregates for other keys, and "more than one row" errors behave as in the
 * original plan. Only the remaining WHERE clauses and the key expressions are
 * evaluated for all rows, as on the build side of a hash join; SQL doesn't
 * fix the evaluation order of WHERE clauses anyway.
 *
 * Locating the original subquery
 * ------------------------------
 * By the time the SubPlan exists, its query has been preprocessed and planned:
 * outer Vars are replaced with Params, inheritance is expanded, sublinks are
 * converted. That tree can't be planned again. So before standard_planner
 * runs, we walk the whole query, find the sublinks that look eligible, and
 * keep a copy of their original subselect. To find that copy again, we stamp
 * the subselect's queryId (unused below the top level) with a tag. The
 * location of each correlation clause gets a tag too: the planner keeps it
 * when it preprocesses the clause, so the processed subquery tells us what the
 * outer operand became - a Param, or an expression over Params when the
 * parent's FROM item was a subquery the planner pulled up. The rewritten query
 * takes that operand as it is. An outer Var in the upper part is tagged in its
 * own location, which replace_outer_var() copies into the Param it creates;
 * if the parent's pull-up replaced the Var, that tag is lost and the SubPlan
 * is left alone. The tags are removed from the caller's query tree once
 * planning is over.
 *
 * The rewritten query replaces the SubPlan's plan and its PlannerInfo in
 * glob->subplans and glob->subroots, so setrefs, SS_finalize_plan and EXPLAIN
 * treat it as the plan the SubPlan always had.
 *
 * With pg_middleout.keyed_lookup on, the rewritten plan is built and costed
 * for every eligible SubPlan, and it replaces the SubPlan's plan when it is
 * estimated to be cheaper than the plain SubPlan and than Memoize by
 * pg_middleout.keyed_lookup_margin times. pg_middleout.force_keyed_lookup
 * applies it to every eligible SubPlan Memoize didn't take, without costing;
 * it is meant for testing.
 *
 * Copyright (c) 2026, Andrei Lepikhov
 *
 * Released under the MIT License; see the LICENSE file in this directory for
 * the full text.
 *
 * IDENTIFICATION
 *	  contrib/pg_middleout/keyed_lookup.c
 *--------------------------------------------------------------------------------
 */

#include "postgres.h"

#include <limits.h>

#include "access/htup_details.h"
#include "catalog/pg_type.h"
#include "commands/explain.h"
#if PG_VERSION_NUM >= 180000
#include "commands/explain_format.h"
#endif
#include "common/hashfn.h"
#include "executor/executor.h"
#include "executor/tuptable.h"
#include "miscadmin.h"
#include "nodes/extensible.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/cost.h"
#include "optimizer/optimizer.h"
#include "optimizer/pathnode.h"
#include "optimizer/planmain.h"
#include "optimizer/planner.h"
#include "utils/datum.h"
#include "utils/guc.h"
#include "utils/hsearch.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/ruleutils.h"

#include "pg_middleout.h"

/*
 * Tags. A subselect's queryId gets KL_QUERYID_MAGIC in the upper half and a
 * counter in the lower one. Var locations get negative values below -1: every
 * consumer of a location treats a negative one as unknown.
 */
#define KL_QUERYID_MAGIC	UINT64CONST(0x4B4C4F4F00000000)
#define KL_QUERYID_MASK		UINT64CONST(0xFFFFFFFF00000000)
#define KL_LOCATION_MAX		100000000

/* Roughly what an allocation costs beyond its size, for the memory estimate */
#define KL_CHUNK_HEADER		16

/* The subquery s is always the only entry of the rewritten query's rtable */
#define KL_SOURCE_RTI		1

static bool enable_keyed_lookup = false;
static bool force_keyed_lookup = false;
static double keyed_lookup_margin = 10.0;
static int	keyed_lookup_mem_limit = 256 * 1024;	/* kB */

static planner_hook_type prev_planner_hook = NULL;

static uint32 kl_query_counter = 0;
static int	kl_location_counter = 0;

/*
 * One correlation clause "inner op outer". Its pointers point into the query
 * tree the clause was taken from.
 */
typedef struct KLKey
{
	OpExpr	   *clause;
	Expr	   *inner;			/* operand of the subquery's own level */
	Var		   *outer;			/* the correlated Var, varlevelsup == 1 */
	bool		inner_is_left;	/* is 'inner' the left operand? */
} KLKey;

/* What kl_analyze_query() found out about a subquery */
typedef struct KLShape
{
	List	   *keys;			/* KLKeys */
	List	   *rest;			/* the other top-level WHERE conjuncts */
	List	   *upper_outer;	/* outer Vars of the upper part */
} KLShape;

/* An eligible sublink found before planning */
typedef struct KLCandidate
{
	uint64		tag;			/* stamped into the subselect's queryId */
	Query	   *query;			/* copy of the original subselect, tagged */
} KLCandidate;

/* Per-planner-call state; planner calls can nest */
typedef struct KLPlanningState
{
	List	   *candidates;
	Bitmapset  *replaced;		/* plan_ids already served by a KeyedLookup */
	Bitmapset  *rejected;		/* plan_ids a KeyedLookup was refused for */
	List	   *tagged_queries; /* original subselects we stamped */
	List	   *tagged_vars;	/* original Vars we stamped ... */
	List	   *saved_locations;	/* ... and their former locations */
	List	   *tagged_clauses; /* original correlation clauses we stamped ... */
	List	   *saved_clause_locations;	/* ... and their former locations */
} KLPlanningState;

static KLPlanningState *kl_state = NULL;

/* Executor state */

typedef struct KLRow
{
	MinimalTuple tuple;
	Datum		keys[FLEXIBLE_ARRAY_MEMBER];
} KLRow;

typedef struct KLBucket
{
	uint32		hash;			/* hash key, must be first */
	List	   *rows;			/* KLRows in the order they were read */
} KLBucket;

typedef struct KeyedLookupState
{
	CustomScanState css;

	int			nkeys;
	AttrNumber *keycols;		/* key columns in the source output */
	bool	   *inner_is_left;
	Oid		   *collations;
	FmgrInfo   *eqfuncs;
	FmgrInfo   *inner_hash;
	FmgrInfo   *outer_hash;
	int16	   *keylen;
	bool	   *keybyval;
	Datum	   *outer_values;	/* parameter values of the current lookup */

	List	   *param_exprs;	/* ExprStates computing the parameters */
	PlanState  *source;
	PlanState  *fallback;		/* rows of s for one key, per call */
	Size		mem_limit;
	Size		mem_used;		/* what the stored rows and their lists take */
	MemoryContext hashcxt;		/* dynahash's own context for the table */

	/*
	 * Keys whose hash has a nonzero bit under evict_mask were evicted to
	 * stay under mem_limit; the fallback serves them. Each overflow evicts
	 * another half of the hash space.
	 */
	uint32		evict_mask;
	int			evict_bits;
	bool		evict_all;		/* all 32 bits taken: hash 0 is evicted too */
	bool		use_fallback;	/* this lookup is served by the fallback */

	MemoryContext tablecxt;
	MemoryContext buildcxt;		/* reset for every source row */
	MemoryContext lookupcxt;	/* reset for every lookup */
	HTAB	   *table;
	bool		built;

	bool		looked_up;		/* cur_rows is set for the current params */
	List	   *cur_rows;
	int			cur_idx;
	bool		matched;

	/* instrumentation */
	double		rows_stored;
	double		rows_skipped;
	uint64		fallback_calls;
	uint64		hits;
	uint64		misses;
} KeyedLookupState;

static Node *kl_create_state(CustomScan *cscan);
static void kl_begin(CustomScanState *node, EState *estate, int eflags);
static TupleTableSlot *kl_exec(CustomScanState *node);
static void kl_end(CustomScanState *node);
static void kl_rescan(CustomScanState *node);
static void kl_explain(CustomScanState *node, List *ancestors,
					   ExplainState *es);

static CustomScanMethods kl_scan_methods = {
	.CustomName = "KeyedLookup",
	.CreateCustomScanState = kl_create_state,
};

static CustomExecMethods kl_exec_methods = {
	.CustomName = "KeyedLookup",
	.BeginCustomScan = kl_begin,
	.ExecCustomScan = kl_exec,
	.EndCustomScan = kl_end,
	.ReScanCustomScan = kl_rescan,
	.ExplainCustomScan = kl_explain,
};


/* ----------------------------------------------------------------------------
 * Analysis of a subquery
 * ----------------------------------------------------------------------------
 */

typedef struct KLOuterRefContext
{
	int			depth;
} KLOuterRefContext;

/*
 * Does the node reference a query level above the one it is evaluated at?
 * 'depth' counts the Query nodes entered on the way down.
 */
static bool
kl_outer_ref_walker(Node *node, KLOuterRefContext *context)
{
	if (node == NULL)
		return false;

	if (IsA(node, Var))
		return ((Var *) node)->varlevelsup > context->depth;
	if (IsA(node, PlaceHolderVar) &&
		((PlaceHolderVar *) node)->phlevelsup > context->depth)
		return true;
	if (IsA(node, Aggref) &&
		((Aggref *) node)->agglevelsup > context->depth)
		return true;
	if (IsA(node, GroupingFunc) &&
		((GroupingFunc *) node)->agglevelsup > context->depth)
		return true;
#if PG_VERSION_NUM >= 180000
	if (IsA(node, ReturningExpr) &&
		((ReturningExpr *) node)->retlevelsup > context->depth)
		return true;
#endif
	if (IsA(node, RangeTblEntry))
	{
		RangeTblEntry *rte = (RangeTblEntry *) node;

		/* A CTE of an upper level is an outer reference too */
		return rte->rtekind == RTE_CTE && rte->ctelevelsup > context->depth;
	}
	if (IsA(node, Query))
	{
		bool		result;

		context->depth++;
		result = query_tree_walker((Query *) node, kl_outer_ref_walker,
								   context, QTW_EXAMINE_RTES_BEFORE);
		context->depth--;
		return result;
	}

	return expression_tree_walker(node, kl_outer_ref_walker, context);
}

static bool
kl_expr_has_outer_refs(Node *node)
{
	KLOuterRefContext context = {0};

	return kl_outer_ref_walker(node, &context);
}

/*
 * Sublinks and CTEs anywhere in the subquery would become subplans of the
 * rewritten query, with plan_ids above the one of the SubPlan we serve. The
 * executor initialises subplans in plan_id order, so the SubPlan's plan could
 * not reference them.
 */
static bool
kl_subplan_maker_walker(Node *node, void *context)
{
	if (node == NULL)
		return false;
	if (IsA(node, SubLink))
		return true;
	if (IsA(node, Query))
	{
		Query	   *query = (Query *) node;

		if (query->cteList != NIL || query->hasSubLinks)
			return true;
		return query_tree_walker(query, kl_subplan_maker_walker, context, 0);
	}
	return expression_tree_walker(node, kl_subplan_maker_walker, context);
}

/*
 * Collect the outer Vars of the upper part of the subquery. Only Vars of the
 * immediate parent are allowed there: they become Params of the rewritten
 * query. Returns false if something else references an upper level.
 */
static bool
kl_upper_outer_walker(Node *node, List **vars)
{
	if (node == NULL)
		return false;

	if (IsA(node, Var))
	{
		Var		   *var = (Var *) node;

		if (var->varlevelsup == 1)
			*vars = lappend(*vars, var);
		return var->varlevelsup > 1;
	}
	if (IsA(node, PlaceHolderVar) ||
		(IsA(node, Aggref) && ((Aggref *) node)->agglevelsup > 0) ||
		IsA(node, GroupingFunc))
		return true;

	return expression_tree_walker(node, kl_upper_outer_walker, vars);
}

static Node *
kl_strip_relabel(Node *node)
{
	while (node && IsA(node, RelabelType))
		node = (Node *) ((RelabelType *) node)->arg;
	return node;
}

/*
 * Is the operator a strict equality that can be hashed for these operands?
 */
static bool
kl_hashable_equality(OpExpr *opexpr)
{
	Oid			lhash;
	Oid			rhash;

	return list_length(opexpr->args) == 2 && !opexpr->opretset &&
		op_strict(opexpr->opno) &&
		op_hashjoinable(opexpr->opno,
						exprType((Node *) linitial(opexpr->args))) &&
		get_op_hash_functions(opexpr->opno, &lhash, &rhash);
}

/*
 * Is the clause "inner = outer_var", where the equality operator is strict and
 * hashable, outer_var belongs to the immediate parent query and 'inner'
 * doesn't reference any upper level?
 */
static KLKey *
kl_match_key(Node *clause)
{
	OpExpr	   *opexpr;
	Node	   *left;
	Node	   *right;
	Node	   *sleft;
	Node	   *sright;
	KLKey	   *key;

	if (!IsA(clause, OpExpr) || !kl_hashable_equality((OpExpr *) clause))
		return NULL;

	opexpr = (OpExpr *) clause;
	left = (Node *) linitial(opexpr->args);
	right = (Node *) lsecond(opexpr->args);
	sleft = kl_strip_relabel(left);
	sright = kl_strip_relabel(right);

	key = palloc0_object(KLKey);
	key->clause = opexpr;
	if (IsA(sright, Var) && ((Var *) sright)->varlevelsup == 1 &&
		!kl_expr_has_outer_refs(left))
	{
		key->inner = (Expr *) left;
		key->outer = (Var *) sright;
		key->inner_is_left = true;
	}
	else if (IsA(sleft, Var) && ((Var *) sleft)->varlevelsup == 1 &&
			 !kl_expr_has_outer_refs(right))
	{
		key->inner = (Expr *) right;
		key->outer = (Var *) sleft;
		key->inner_is_left = false;
	}
	else
	{
		pfree(key);
		return NULL;
	}

	return key;
}

/*
 * Can the scan/join part of the subquery be computed once for all values of
 * its correlation keys?
 *
 * The FROM list and the WHERE clauses other than the keys may not reference
 * upper query levels: they are evaluated once, for every key. The upper part
 * (target list, HAVING, LIMIT and the like) runs per call, so it may
 * reference the immediate parent. Volatile functions anywhere are out: the
 * scan/join part would evaluate them a different number of times.
 *
 * The query is not modified.
 */
static bool
kl_analyze_query(Query *query, KLShape *shape)
{
	List	   *conjuncts;
	ListCell   *lc;
	List	   *saved_tlist;
	Node	   *saved_quals;
	Node	   *saved_having;
	Node	   *saved_limit_count;
	Node	   *saved_limit_offset;
	List	   *saved_windows;
	KLOuterRefContext context = {0};
	bool		has_outer_refs;

	memset(shape, 0, sizeof(KLShape));

	if (query->commandType != CMD_SELECT || query->utilityStmt != NULL ||
		query->setOperations != NULL || query->hasRecursive ||
		query->hasModifyingCTE || query->hasForUpdate ||
		query->rowMarks != NIL || query->groupingSets != NIL ||
		query->jointree == NULL || query->jointree->quals == NULL)
		return false;

	if (kl_subplan_maker_walker((Node *) query, NULL) ||
		contain_volatile_functions((Node *) query))
		return false;

	conjuncts = make_ands_implicit((Expr *) query->jointree->quals);
	foreach(lc, conjuncts)
	{
		Node	   *clause = (Node *) lfirst(lc);
		KLKey	   *key = kl_match_key(clause);

		if (key != NULL)
			shape->keys = lappend(shape->keys, key);
		else
			shape->rest = lappend(shape->rest, clause);
	}

	if (shape->keys == NIL)
		return false;

	/* The scan/join part without the keys may not reference upper levels */
	saved_tlist = query->targetList;
	saved_quals = query->jointree->quals;
	saved_having = query->havingQual;
	saved_limit_count = query->limitCount;
	saved_limit_offset = query->limitOffset;
	saved_windows = query->windowClause;

	query->targetList = NIL;
	query->jointree->quals = shape->rest == NIL ? NULL :
		(Node *) make_ands_explicit(shape->rest);
	query->havingQual = NULL;
	query->limitCount = NULL;
	query->limitOffset = NULL;
	query->windowClause = NIL;

	has_outer_refs = query_tree_walker(query, kl_outer_ref_walker, &context,
									   QTW_EXAMINE_RTES_BEFORE);

	query->targetList = saved_tlist;
	query->jointree->quals = saved_quals;
	query->havingQual = saved_having;
	query->limitCount = saved_limit_count;
	query->limitOffset = saved_limit_offset;
	query->windowClause = saved_windows;

	if (has_outer_refs)
		return false;

	/* The upper part may reference the parent's columns only */
	if (kl_upper_outer_walker((Node *) query->targetList, &shape->upper_outer) ||
		kl_upper_outer_walker(query->havingQual, &shape->upper_outer) ||
		kl_upper_outer_walker(query->limitCount, &shape->upper_outer) ||
		kl_upper_outer_walker(query->limitOffset, &shape->upper_outer) ||
		kl_upper_outer_walker((Node *) query->windowClause, &shape->upper_outer))
		return false;

	return true;
}


/* ----------------------------------------------------------------------------
 * Tagging the original query tree
 * ----------------------------------------------------------------------------
 */

static int
kl_next_location_tag(void)
{
	if (++kl_location_counter > KL_LOCATION_MAX)
		kl_location_counter = 1;
	return -1 - kl_location_counter;
}

static void
kl_tag_var(Var *var, KLPlanningState *state)
{
	state->tagged_vars = lappend(state->tagged_vars, var);
	state->saved_locations = lappend_int(state->saved_locations, var->location);
	var->location = kl_next_location_tag();
}

static void
kl_tag_candidate(Query *query, KLPlanningState *state)
{
	KLShape		shape;
	KLCandidate *cand;
	ListCell   *lc;

	/* Not ours, or already seen */
	if (query->queryId != 0)
		return;

	if (!kl_analyze_query(query, &shape))
		return;

	foreach(lc, shape.keys)
	{
		OpExpr	   *clause = ((KLKey *) lfirst(lc))->clause;

		state->tagged_clauses = lappend(state->tagged_clauses, clause);
		state->saved_clause_locations =
			lappend_int(state->saved_clause_locations, clause->location);
		clause->location = kl_next_location_tag();
	}
	foreach(lc, shape.upper_outer)
		kl_tag_var((Var *) lfirst(lc), state);

	state->tagged_queries = lappend(state->tagged_queries, query);
	query->queryId = KL_QUERYID_MAGIC | (uint64) (++kl_query_counter);

	cand = palloc_object(KLCandidate);
	cand->tag = query->queryId;
	cand->query = copyObject(query);
	state->candidates = lappend(state->candidates, cand);
}

static bool
kl_prepare_walker(Node *node, KLPlanningState *state)
{
	if (node == NULL)
		return false;

	if (IsA(node, SubLink))
	{
		SubLink    *sublink = (SubLink *) node;

		if (sublink->subLinkType != CTE_SUBLINK &&
			sublink->subselect != NULL && IsA(sublink->subselect, Query))
			kl_tag_candidate((Query *) sublink->subselect, state);
		/* and go on into the subselect and the test expression */
	}
	else if (IsA(node, Query))
		return query_tree_walker((Query *) node, kl_prepare_walker, state, 0);

	return expression_tree_walker(node, kl_prepare_walker, state);
}

static void
kl_remove_tags(KLPlanningState *state)
{
	ListCell   *lc;
	int			i;

	/* Backwards, in case a node was stamped twice */
	for (i = list_length(state->tagged_vars) - 1; i >= 0; i--)
	{
		Var		   *var = (Var *) list_nth(state->tagged_vars, i);

		var->location = list_nth_int(state->saved_locations, i);
	}
	for (i = list_length(state->tagged_clauses) - 1; i >= 0; i--)
	{
		OpExpr	   *clause = (OpExpr *) list_nth(state->tagged_clauses, i);

		clause->location = list_nth_int(state->saved_clause_locations, i);
	}

	foreach(lc, state->tagged_queries)
		((Query *) lfirst(lc))->queryId = 0;
}

static PlannedStmt *
kl_planner(Query *parse, const char *query_string, int cursorOptions,
		   ParamListInfo boundParams
#if PG_VERSION_NUM >= 190000
		   ,ExplainState *es
#endif
)
{
	KLPlanningState *saved_state = kl_state;
	KLPlanningState *volatile state = NULL;
	PlannedStmt *result;

	if (enable_keyed_lookup || force_keyed_lookup)
		state = palloc0_object(KLPlanningState);

	PG_TRY();
	{
		kl_state = state;
		if (state != NULL)
			kl_prepare_walker((Node *) parse, state);

		if (prev_planner_hook)
			result = prev_planner_hook(parse, query_string, cursorOptions,
									   boundParams
#if PG_VERSION_NUM >= 190000
									   ,es
#endif
				);
		else
			result = standard_planner(parse, query_string, cursorOptions,
									  boundParams
#if PG_VERSION_NUM >= 190000
									  ,es
#endif
				);
	}
	PG_FINALLY();
	{
		if (state != NULL)
			kl_remove_tags(state);
		kl_state = saved_state;
	}
	PG_END_TRY();

	return result;
}


/* ----------------------------------------------------------------------------
 * Rewriting the subquery
 * ----------------------------------------------------------------------------
 */

bool
keyed_lookup_enabled(void)
{
	return (enable_keyed_lookup || force_keyed_lookup) && kl_state != NULL &&
		kl_state->candidates != NIL;
}

bool
keyed_lookup_forced(void)
{
	return force_keyed_lookup;
}

bool
keyed_lookup_done(SubPlan *splan)
{
	return kl_state != NULL &&
		bms_is_member(splan->plan_id, kl_state->replaced);
}

static KLCandidate *
kl_find_candidate(uint64 tag)
{
	ListCell   *lc;

	if (kl_state == NULL || (tag & KL_QUERYID_MASK) != KL_QUERYID_MAGIC)
		return NULL;

	foreach(lc, kl_state->candidates)
	{
		KLCandidate *cand = (KLCandidate *) lfirst(lc);

		if (cand->tag == tag)
			return cand;
	}
	return NULL;
}

typedef struct KLParamSearch
{
	int			location;
	Param	   *param;
	bool		ambiguous;
} KLParamSearch;

/* Find the PARAM_EXEC Param that replaced the Var with the given location */
static bool
kl_param_walker(Node *node, KLParamSearch *context)
{
	if (node == NULL)
		return false;

	if (IsA(node, Param))
	{
		Param	   *param = (Param *) node;

		if (param->paramkind == PARAM_EXEC &&
			param->location == context->location)
		{
			if (context->param != NULL &&
				context->param->paramid != param->paramid)
				context->ambiguous = true;
			context->param = param;
		}
		return false;
	}
	if (IsA(node, Query))
		return query_tree_walker((Query *) node, kl_param_walker, context, 0);

	return expression_tree_walker(node, kl_param_walker, context);
}

typedef struct KLClauseSearch
{
	int			location;
	OpExpr	   *clause;
	bool		ambiguous;
} KLClauseSearch;

/* Find the processed form of the correlation clause with the given location */
static bool
kl_clause_walker(Node *node, KLClauseSearch *context)
{
	if (node == NULL)
		return false;

	if (IsA(node, OpExpr) && ((OpExpr *) node)->location == context->location)
	{
		if (context->clause != NULL && !equal(context->clause, node))
			context->ambiguous = true;
		context->clause = (OpExpr *) node;
	}
	if (IsA(node, Query))
		return query_tree_walker((Query *) node, kl_clause_walker, context, 0);

	return expression_tree_walker(node, kl_clause_walker, context);
}

static bool
kl_collect_params_walker(Node *node, Bitmapset **params)
{
	if (node == NULL)
		return false;
	if (IsA(node, Param) && ((Param *) node)->paramkind == PARAM_EXEC)
		*params = bms_add_member(*params, ((Param *) node)->paramid);
	return expression_tree_walker(node, kl_collect_params_walker, params);
}

/* Columns of s, and the Params that replace the parent's Vars */
typedef struct KLRewriteContext
{
	List	   *columns;		/* level-0 Vars the upper part needs */
	PlannerInfo *subroot;		/* the original planned subquery */
	Bitmapset  *parParams;		/* parameters of the SubPlan */
	Bitmapset  *used_params;	/* ... the rewritten query references */
	bool		failed;
} KLRewriteContext;

static bool
kl_collect_columns_walker(Node *node, KLRewriteContext *context)
{
	if (node == NULL)
		return false;

	if (IsA(node, Var))
	{
		if (((Var *) node)->varlevelsup == 0 &&
			!list_member(context->columns, node))
			context->columns = lappend(context->columns, node);
		return false;
	}
	return expression_tree_walker(node, kl_collect_columns_walker, context);
}

static int
list_index_of(List *list, void *datum)
{
	ListCell   *lc;

	foreach(lc, list)
	{
		if (equal(lfirst(lc), datum))
			return foreach_current_index(lc);
	}
	return -1;
}

/*
 * Turn the upper part of the subquery into one over s: its own Vars become
 * Vars of s, the parent's Vars become the SubPlan's Params.
 */
static Node *
kl_rewrite_mutator(Node *node, KLRewriteContext *context)
{
	if (node == NULL)
		return NULL;

	if (IsA(node, Var))
	{
		Var		   *var = (Var *) node;

		if (var->varlevelsup == 0)
		{
			int			col = list_index_of(context->columns, var);

			if (col < 0)
			{
				context->failed = true;
				return node;
			}
			return (Node *) makeVar(KL_SOURCE_RTI, col + 1, var->vartype,
									var->vartypmod, var->varcollid, 0);
		}
		else if (var->varlevelsup == 1)
		{
			KLParamSearch search = {var->location, NULL, false};

			kl_param_walker((Node *) context->subroot->parse, &search);
			if (search.param == NULL || search.ambiguous ||
				!bms_is_member(search.param->paramid, context->parParams))
			{
				context->failed = true;
				return node;
			}
			context->used_params = bms_add_member(context->used_params,
												  search.param->paramid);
			return (Node *) copyObject(search.param);
		}

		context->failed = true;
		return node;
	}

	return expression_tree_mutator(node, kl_rewrite_mutator, context);
}

#if PG_VERSION_NUM >= 180000
/*
 * Replace the grouping Vars, which point to the RTE_GROUP entry, with the
 * grouping expressions, as the planner does in flatten_group_exprs(). The
 * upper part moves to a new query level that has no RTE_GROUP.
 */
typedef struct KLGroupContext
{
	Index		group_rti;
	List	   *groupexprs;
} KLGroupContext;

static Node *
kl_flatten_group_mutator(Node *node, KLGroupContext *context)
{
	if (node == NULL)
		return NULL;

	if (IsA(node, Var))
	{
		Var		   *var = (Var *) node;

		if (var->varlevelsup == 0 && var->varno == context->group_rti)
			return copyObject(list_nth(context->groupexprs,
									   var->varattno - 1));
		return node;
	}
	return expression_tree_mutator(node, kl_flatten_group_mutator, context);
}

static void
kl_flatten_group_rte(Query *query)
{
	KLGroupContext context = {0};
	ListCell   *lc;

	if (!query->hasGroupRTE)
		return;

	foreach(lc, query->rtable)
	{
		RangeTblEntry *rte = (RangeTblEntry *) lfirst(lc);

		if (rte->rtekind == RTE_GROUP)
		{
			RangeTblEntry *dummy = makeNode(RangeTblEntry);

			context.group_rti = foreach_current_index(lc) + 1;
			context.groupexprs = rte->groupexprs;

			/*
			 * The entry stays, so that the other range table indexes don't
			 * move, but as an RTE_RESULT outside the join tree.
			 */
			dummy->rtekind = RTE_RESULT;
			dummy->eref = makeAlias("*RESULT*", NIL);
			lfirst(lc) = dummy;
			break;
		}
	}

	query->targetList = (List *)
		kl_flatten_group_mutator((Node *) query->targetList, &context);
	query->havingQual =
		kl_flatten_group_mutator(query->havingQual, &context);
	query->hasGroupRTE = false;
}
#endif

/*
 * Build the rewritten query (see the header comment). Returns NULL if some
 * outer reference can't be mapped to a SubPlan parameter.
 */
static Query *
kl_rewrite_query(Query *query, KLShape *shape, PlannerInfo *subroot,
				 SubPlan *splan, Query **fallback)
{
	KLRewriteContext context = {0};
	Query	   *s;
	List	   *fallback_quals = NIL;
	Query	   *top;
	RangeTblEntry *rte;
	RangeTblRef *rtr;
	List	   *colnames = NIL;
	List	   *quals = NIL;
	int			ncolumns;
	ListCell   *lc;
	int			i;

#if PG_VERSION_NUM >= 180000
	kl_flatten_group_rte(query);
#endif

	context.subroot = subroot;
	foreach(lc, splan->parParam)
		context.parParams = bms_add_member(context.parParams, lfirst_int(lc));

	/* Columns of s: whatever the upper part needs, then the keys */
	kl_collect_columns_walker((Node *) query->targetList, &context);
	kl_collect_columns_walker(query->havingQual, &context);
	kl_collect_columns_walker(query->limitCount, &context);
	kl_collect_columns_walker(query->limitOffset, &context);
	kl_collect_columns_walker((Node *) query->windowClause, &context);
	ncolumns = list_length(context.columns);

	s = copyObject(query);
	s->targetList = NIL;
	i = 0;
	foreach(lc, context.columns)
	{
		char	   *name = psprintf("kl_col%d", ++i);

		s->targetList = lappend(s->targetList,
								makeTargetEntry((Expr *) copyObject(lfirst(lc)),
												i, name, false));
		colnames = lappend(colnames, makeString(pstrdup(name)));
	}
	i = 0;
	foreach(lc, shape->keys)
	{
		KLKey	   *key = (KLKey *) lfirst(lc);
		char	   *name = psprintf("kl_key%d", ++i);

		s->targetList = lappend(s->targetList,
								makeTargetEntry((Expr *) copyObject(key->inner),
												list_length(s->targetList) + 1,
												name, false));
		colnames = lappend(colnames, makeString(pstrdup(name)));
	}

	s->jointree->quals = shape->rest == NIL ? NULL :
		(Node *) make_ands_explicit(copyObject(shape->rest));
	s->groupClause = NIL;
	s->groupDistinct = false;
	s->havingQual = NULL;
	s->sortClause = NIL;
	s->distinctClause = NIL;
	s->hasDistinctOn = false;
	s->windowClause = NIL;
	s->hasAggs = false;
	s->hasWindowFuncs = false;
	s->hasTargetSRFs = false;
	s->limitCount = NULL;
	s->limitOption = LIMIT_OPTION_COUNT;
	/* OFFSET 0 keeps s from being pulled up and quals from being pushed in */
	s->limitOffset = (Node *) makeConst(INT8OID, -1, InvalidOid,
										sizeof(int64), Int64GetDatum(0),
										false, FLOAT8PASSBYVAL);
	s->queryId = 0;

	rte = makeNode(RangeTblEntry);
	rte->rtekind = RTE_SUBQUERY;
	rte->subquery = s;
	rte->alias = makeAlias("keyed_lookup", NIL);
	rte->eref = makeAlias("keyed_lookup", colnames);
	rte->lateral = false;
	rte->inh = false;
	rte->inFromCl = true;

	rtr = makeNode(RangeTblRef);
	rtr->rtindex = KL_SOURCE_RTI;

	/*
	 * The correlation clauses, now over s. The outer operand comes from the
	 * processed subquery, where the planner has already turned it into Params.
	 */
	i = 0;
	foreach(lc, shape->keys)
	{
		KLKey	   *key = (KLKey *) lfirst(lc);
		KLClauseSearch search = {key->clause->location, NULL, false};
		OpExpr	   *clause;
		Node	   *inner;
		Node	   *outer;

		kl_clause_walker((Node *) subroot->parse, &search);
		if (search.clause == NULL || search.ambiguous ||
			!kl_hashable_equality(search.clause))
			return NULL;

		clause = (OpExpr *) copyObject(search.clause);
		outer = key->inner_is_left ? lsecond(clause->args) :
			linitial(clause->args);
		if (contain_var_clause(outer) || contain_volatile_functions(outer))
			return NULL;
		kl_collect_params_walker(outer, &context.used_params);

		/* The same clause inside s, for the per-key fallback */
		{
			OpExpr	   *fclause = (OpExpr *) copyObject(clause);
			Node	   *finner = (Node *) copyObject(key->inner);
			Node	   *fouter = copyObject(outer);

			fclause->args = key->inner_is_left ?
				list_make2(finner, fouter) : list_make2(fouter, finner);
			fallback_quals = lappend(fallback_quals, fclause);
		}

		inner = (Node *) makeVar(KL_SOURCE_RTI, ncolumns + (++i),
								 exprType((Node *) key->inner),
								 exprTypmod((Node *) key->inner),
								 exprCollation((Node *) key->inner), 0);
		clause->args = key->inner_is_left ?
			list_make2(inner, outer) : list_make2(outer, inner);
		quals = lappend(quals, clause);
	}

	/*
	 * The fallback is s with the correlation clauses put back: the rows of s
	 * for one key, computed the way the original plan computes them.
	 */
	*fallback = copyObject(s);
	(*fallback)->limitOffset = NULL;
	(*fallback)->jointree->quals = (Node *)
		make_ands_explicit(list_concat(make_ands_implicit((Expr *) (*fallback)->jointree->quals),
									   fallback_quals));

	top = makeNode(Query);
	top->commandType = CMD_SELECT;
	top->querySource = QSRC_ORIGINAL;
	top->canSetTag = true;
	top->rtable = list_make1(rte);
	top->jointree = makeFromExpr(list_make1(rtr),
								 (Node *) make_ands_explicit(quals));
	top->targetList = (List *)
		kl_rewrite_mutator((Node *) query->targetList, &context);
	top->havingQual = kl_rewrite_mutator(query->havingQual, &context);
	top->limitCount = kl_rewrite_mutator(query->limitCount, &context);
	top->limitOffset = kl_rewrite_mutator(query->limitOffset, &context);
	top->windowClause = (List *)
		kl_rewrite_mutator((Node *) query->windowClause, &context);
	top->groupClause = query->groupClause;
	top->groupDistinct = query->groupDistinct;
	top->sortClause = query->sortClause;
	top->distinctClause = query->distinctClause;
	top->hasDistinctOn = query->hasDistinctOn;
	top->limitOption = query->limitOption;
	top->hasAggs = query->hasAggs;
	top->hasWindowFuncs = query->hasWindowFuncs;
	top->hasTargetSRFs = query->hasTargetSRFs;

	if (context.failed)
		return NULL;

	/*
	 * The rewritten query must use exactly the SubPlan's parameters: they are
	 * what the SubPlan passes in on every call.
	 */
	if (!bms_equal(context.used_params, context.parParams))
		return NULL;

	return top;
}


/* ----------------------------------------------------------------------------
 * Plan construction
 * ----------------------------------------------------------------------------
 */

/*
 * Is the clause "s.column op outer", with a hashable, strict equality and an
 * outer operand that doesn't depend on s (Params, constants)? Then return the
 * column number and the outer operand.
 */
static bool
kl_match_lookup_clause(Node *clause, AttrNumber *col, Expr **outer,
					   bool *inner_is_left)
{
	OpExpr	   *opexpr;
	Node	   *left;
	Node	   *right;

	if (!IsA(clause, OpExpr) || !kl_hashable_equality((OpExpr *) clause))
		return false;

	opexpr = (OpExpr *) clause;
	left = (Node *) linitial(opexpr->args);
	right = (Node *) lsecond(opexpr->args);

	if (IsA(kl_strip_relabel(left), Var) &&
		((Var *) kl_strip_relabel(left))->varno == KL_SOURCE_RTI &&
		!contain_var_clause(right) && !contain_volatile_functions(right))
	{
		*col = ((Var *) kl_strip_relabel(left))->varattno;
		*outer = (Expr *) right;
		*inner_is_left = true;
		return true;
	}
	if (IsA(kl_strip_relabel(right), Var) &&
		((Var *) kl_strip_relabel(right))->varno == KL_SOURCE_RTI &&
		!contain_var_clause(left) && !contain_volatile_functions(left))
	{
		*col = ((Var *) kl_strip_relabel(right))->varattno;
		*outer = (Expr *) left;
		*inner_is_left = false;
		return true;
	}
	return false;
}

/* Find the plan node pointer that holds the Subquery Scan on s */
static Plan **
kl_find_source_scan(Plan **planp)
{
	Plan	   *plan = *planp;
	Plan	  **found;

	if (plan == NULL)
		return NULL;
	if (IsA(plan, SubqueryScan) &&
		((SubqueryScan *) plan)->scan.scanrelid == KL_SOURCE_RTI)
		return planp;

	if ((found = kl_find_source_scan(&plan->lefttree)) != NULL)
		return found;
	return kl_find_source_scan(&plan->righttree);
}

/*
 * Plan the fallback query as a new subquery RTE of 'root' and return a
 * SubqueryScan over its plan, or NULL if something is off. The query
 * references the SubPlan's parameters as Params; 'params' are their IDs.
 */
static SubqueryScan *
kl_plan_fallback(PlannerInfo *root, Query *query, Bitmapset *params,
				 List *source_tlist)
{
	PlannerGlobal *glob = root->glob;
	Index		rti = list_length(root->parse->rtable) + 1;
	int			nsubplans = list_length(glob->subplans);
	RangeTblEntry *rte;
	RelOptInfo *rel;
	RelOptInfo *final_rel;
	List	   *colnames = NIL;
	List	   *tlist = NIL;
	Plan	   *plan;
	SubqueryScan *scan;
	ListCell   *lc;
	ListCell   *lc2;

	if (rti != root->simple_rel_array_size)
		return NULL;

	foreach(lc, query->targetList)
	{
		TargetEntry *tle = (TargetEntry *) lfirst(lc);

		colnames = lappend(colnames, makeString(pstrdup(tle->resname)));
	}

	rte = makeNode(RangeTblEntry);
	rte->rtekind = RTE_SUBQUERY;
	rte->subquery = copyObject(query);
	rte->alias = makeAlias("keyed_lookup_fallback", NIL);
	rte->eref = makeAlias("keyed_lookup_fallback", colnames);
	rte->lateral = false;
	rte->inh = false;
	rte->inFromCl = false;

	root->parse->rtable = lappend(root->parse->rtable, rte);
	expand_planner_arrays(root, 1);
	root->simple_rte_array[rti] = rte;
	rel = build_simple_rel(root, rti, NULL);

#if PG_VERSION_NUM >= 190000
	rel->subroot = subquery_planner(glob, query,
									choose_plan_name(glob, "keyed_lookup_fallback",
													 false),
									root, NULL, false, 0.0, NULL);
#else
	rel->subroot = subquery_planner(glob, query, root, false, 0.0, NULL);
#endif
	if (root->plan_params != NIL || list_length(glob->subplans) != nsubplans)
		return NULL;

	/* As for the rewritten query: the parameters come from the parent */
	rel->subroot->outer_params = bms_union(rel->subroot->outer_params, params);

	final_rel = fetch_upper_rel(rel->subroot, UPPERREL_FINAL, NULL);
	plan = create_plan(rel->subroot, final_rel->cheapest_total_path);
	if (list_length(glob->subplans) != nsubplans)
		return NULL;

	/* Its rows must look like the rows of s */
	if (list_length(plan->targetlist) != list_length(source_tlist))
		return NULL;
	forboth(lc, plan->targetlist, lc2, source_tlist)
	{
		TargetEntry *tle = (TargetEntry *) lfirst(lc);

		if (exprType((Node *) tle->expr) !=
			exprType((Node *) ((TargetEntry *) lfirst(lc2))->expr))
			return NULL;
		tlist = lappend(tlist,
						makeTargetEntry((Expr *) makeVarFromTargetEntry(rti, tle),
										tle->resno,
										tle->resname ? pstrdup(tle->resname) : NULL,
										false));
	}

	scan = makeNode(SubqueryScan);
	scan->scan.plan.targetlist = tlist;
	scan->scan.scanrelid = rti;
	scan->subplan = plan;
	scan->scanstatus = SUBQUERY_SCAN_UNKNOWN;
	scan->scan.plan.startup_cost = plan->startup_cost;
	scan->scan.plan.total_cost = plan->total_cost;
	scan->scan.plan.plan_rows = plan->plan_rows;
	scan->scan.plan.plan_width = plan->plan_width;
	scan->scan.plan.parallel_safe = plan->parallel_safe;

	return scan;
}

/*
 * Collect the nodes on the way from 'plan' down to 'target', top first,
 * 'target' itself excluded. Returns false if 'target' isn't below 'plan'.
 */
static bool
kl_path_to(Plan *plan, Plan *target, List **path)
{
	if (plan == NULL)
		return false;
	if (plan == target)
		return true;
	*path = lappend(*path, plan);
	if (kl_path_to(plan->lefttree, target, path) ||
		kl_path_to(plan->righttree, target, path))
		return true;
	*path = list_delete_last(*path);
	return false;
}

/*
 * The costs of 'plan' once its node 'scan' costs 'new_startup' / 'new_total'
 * instead of its own.
 *
 * The nodes above the scan of s have one input each. Going up from the
 * scan, every node passes the change of its input's costs on: a node that
 * reads its whole input before returning a row (Agg, Sort, ...) has its
 * input's total cost in its startup cost; a node that reads only part of its
 * input (Limit, ...) costs less than its input in total, and gets the same
 * fraction of the new input's run cost; any other node adds its own work to
 * its input's.
 */
static void
kl_recost_upper(Plan *plan, Plan *scan, Cost new_startup, Cost new_total,
				Cost *startup, Cost *total)
{
	List	   *path = NIL;
	Cost		old_s = scan->startup_cost;
	Cost		old_t = scan->total_cost;
	Cost		new_s = new_startup;
	Cost		new_t = new_total;
	int			i;

	if (!kl_path_to(plan, scan, &path))
		elog(ERROR, "keyed lookup source scan is not in the plan");

	for (i = list_length(path) - 1; i >= 0; i--)
	{
		Plan	   *node = (Plan *) list_nth(path, i);
		Cost		s = node->startup_cost;
		Cost		t = node->total_cost;
		Cost		ns;
		Cost		nt;

		if (t < old_t)
		{
			double		frac = 1.0;

			if (old_t > old_s)
				frac = Max(Min((t - s) / (old_t - old_s), 1.0), 0.0);
			ns = s - old_s + new_s;
			nt = ns + frac * (new_t - new_s);
		}
		else if (s >= old_t)
		{
			ns = s - old_t + new_t;
			nt = t - old_t + new_t;
		}
		else
		{
			ns = s - old_s + new_s;
			nt = t - old_t + new_t;
		}
		ns = Max(ns, 0.0);
		nt = Max(nt, ns);

		old_s = s;
		old_t = t;
		new_s = ns;
		new_t = nt;
	}

	*startup = new_s;
	*total = new_t;
}

/*
 * The share of the hash space the build is expected to evict to stay under
 * keyed_lookup_mem_limit, for 'rows' rows of 'width' bytes with 'nkeys' keys:
 * 0, 1/2, 3/4, ... A row takes its minimal tuple, its KLRow with the key
 * Datums and a list cell, each allocation with a chunk header; the buckets
 * and the keys that aren't passed by value are left out.
 */
static double
kl_evicted_share(double rows, int width, int nkeys)
{
	double		row_space;
	double		size;
	double		limit = (double) keyed_lookup_mem_limit * 1024.0;
	double		kept = 1.0;

	row_space = MAXALIGN(SizeofMinimalTupleHeader + width) +
		MAXALIGN(offsetof(KLRow, keys) + nkeys * sizeof(Datum)) +
		sizeof(ListCell) + 2 * KL_CHUNK_HEADER;
	size = rows * row_space;

	while (size * kept > limit && kept > 1.0e-9)
		kept /= 2.0;

	return 1.0 - kept;
}

/*
 * Undo what a refused attempt left in the planner's global state.
 *
 * Planning the rewritten query or the fallback may have made subplans of its
 * own - the InitPlans of a min/max aggregate that create_plan() adds, for
 * one. Nothing references them, but SS_finalize_plan(), setrefs and the
 * executor would still process them as members of the statement. Set them
 * to NULL, as setrefs.c does with the members of an AlternativeSubPlan it
 * didn't choose; the plan_ids stay taken. The Params a refused plan asked the
 * parent for are dropped too: the next SubPlan of the same level is checked
 * against the parent's plan_params.
 */
static void
kl_forget_attempt(PlannerGlobal *glob, int nsubplans, PlannerInfo *parent_root,
				  List *saved_plan_params)
{
	ListCell   *lc;

	for_each_from(lc, glob->subplans, nsubplans)
		lfirst(lc) = NULL;

	if (parent_root != NULL)
		parent_root->plan_params = saved_plan_params;
}

static bool kl_try_subplan(PlannerInfo *root, SubPlan *splan, double calls,
						   Cost rival_cost);

/*
 * Serve the SubPlan from a KeyedLookup if it is applicable and, unless
 * 'rival_cost' is negative, if its cost over 'calls' calls is lower than
 * 'rival_cost' by keyed_lookup_margin times. 'rival_cost' is what the best
 * other strategy costs over the same calls.
 */
bool
keyed_lookup_subplan(PlannerInfo *root, SubPlan *splan, double calls,
					 Cost rival_cost)
{
	PlannerGlobal *glob = root->glob;
	int			nsubplans = list_length(glob->subplans);
	PlannerInfo *parent_root;
	List	   *saved_plan_params;

	parent_root = ((PlannerInfo *) list_nth(glob->subroots,
											splan->plan_id - 1))->parent_root;
	saved_plan_params = parent_root != NULL ? parent_root->plan_params : NIL;

	if (kl_try_subplan(root, splan, calls, rival_cost))
		return true;

	kl_forget_attempt(glob, nsubplans, parent_root, saved_plan_params);

	/* Don't plan it again for another copy of the same SubPlan */
	if (kl_state != NULL)
		kl_state->rejected = bms_add_member(kl_state->rejected,
											splan->plan_id);
	return false;
}

static bool
kl_try_subplan(PlannerInfo *root, SubPlan *splan, double calls,
			   Cost rival_cost)
{
	PlannerGlobal *glob = root->glob;
	PlannerInfo *subroot;
	PlannerInfo *newroot;
	KLCandidate *cand;
	Plan	   *orig_plan;
	Query	   *query;
	KLShape		shape;
	Query	   *fallback_query;
	SubqueryScan *fallback;
	Bitmapset  *parParams = NULL;
	RelOptInfo *final_rel;
	Path	   *best_path;
	Plan	   *plan;
	Plan	  **scanp;
	SubqueryScan *scan;
	CustomScan *cscan;
	List	   *keycols = NIL;
	List	   *opnos = NIL;
	List	   *collations = NIL;
	List	   *inner_is_left = NIL;
	List	   *params = NIL;
	List	   *other_quals = NIL;
	List	   *scan_tlist = NIL;
	int			nsubplans;
	double		tuple_fraction;
	Cost		build_cost;
	Cost		lookup_startup;
	Cost		lookup_total;
	Cost		run_startup;
	Cost		run_total;
	Cost		sp_startup_cost;
	Cost		sp_per_call_cost;
	Cost		kl_cost;
	double		evicted;
	QualCost	qual_cost;
	ListCell   *lc;

	if (!keyed_lookup_enabled() || keyed_lookup_done(splan) ||
		bms_is_member(splan->plan_id, kl_state->rejected))
		return false;

	if (splan->args == NIL || splan->useHashTable ||
		splan->subLinkType == CTE_SUBLINK)
		return false;

	subroot = (PlannerInfo *) list_nth(glob->subroots, splan->plan_id - 1);
	cand = kl_find_candidate(subroot->parse->queryId);
	if (cand == NULL || subroot->parent_root == NULL)
		return false;

	orig_plan = (Plan *) list_nth(glob->subplans, splan->plan_id - 1);
	if (orig_plan == NULL)
		return false;

	query = copyObject(cand->query);
	if (!kl_analyze_query(query, &shape))
		return false;

	query = kl_rewrite_query(query, &shape, subroot, splan, &fallback_query);
	if (query == NULL)
		return false;

	/* The same fractions make_subplan() uses */
	if (splan->subLinkType == EXISTS_SUBLINK)
		tuple_fraction = 1.0;
	else if (splan->subLinkType == ALL_SUBLINK ||
			 splan->subLinkType == ANY_SUBLINK)
		tuple_fraction = 0.5;
	else
		tuple_fraction = 0.0;

	/*
	 * Plan the rewritten query at the level of the original one. It has no
	 * outer Vars left - they are Params already - so it asks the parent for
	 * nothing. It must not create subplans either (see
	 * kl_subplan_maker_walker()); if it did, give up and leave them unused.
	 */
	nsubplans = list_length(glob->subplans);
#if PG_VERSION_NUM >= 190000
	/*
	 * A name of its own: extensions such as pg_plan_advice keep per-name
	 * state about the range table of the original subquery.
	 */
	newroot = subquery_planner(glob, query,
							   choose_plan_name(glob,
												psprintf("%s_kl", splan->plan_name),
												false),
							   subroot->parent_root, NULL, false,
							   tuple_fraction, NULL);
#else
	newroot = subquery_planner(glob, query, subroot->parent_root, false,
							   tuple_fraction, NULL);
#endif
	if (list_length(glob->subplans) != nsubplans ||
		subroot->parent_root->plan_params != NIL)
		return false;

	final_rel = fetch_upper_rel(newroot, UPPERREL_FINAL, NULL);
	best_path = final_rel->cheapest_total_path;
	plan = create_plan(newroot, best_path);

	/*
	 * create_plan() can add subplans too: the InitPlans of a min/max
	 * aggregate in a FROM subquery. Check again.
	 */
	if (list_length(glob->subplans) != nsubplans)
		return false;

	/* The SubPlan reads the output by position; keep its shape */
	if (splan->subLinkType != EXISTS_SUBLINK)
	{
		ListCell   *lc2;

		if (list_length(plan->targetlist) != list_length(orig_plan->targetlist))
			return false;
		forboth(lc, plan->targetlist, lc2, orig_plan->targetlist)
		{
			if (exprType((Node *) ((TargetEntry *) lfirst(lc))->expr) !=
				exprType((Node *) ((TargetEntry *) lfirst(lc2))->expr))
				return false;
		}
	}

	/* Don't make a parallel-safe SubPlan parallel-unsafe */
	if (orig_plan->parallel_safe && !plan->parallel_safe)
		return false;

	/* Find the Subquery Scan on s and split its filter into lookup keys */
	scanp = kl_find_source_scan(&plan);
	if (scanp == NULL)
		return false;
	scan = (SubqueryScan *) *scanp;

	foreach(lc, scan->scan.plan.qual)
	{
		Node	   *clause = (Node *) lfirst(lc);
		AttrNumber	col;
		Expr	   *outer;
		bool		left;

		if (kl_match_lookup_clause(clause, &col, &outer, &left))
		{
			keycols = lappend_int(keycols, col);
			opnos = lappend_oid(opnos, ((OpExpr *) clause)->opno);
			collations = lappend_oid(collations,
									 ((OpExpr *) clause)->inputcollid);
			inner_is_left = lappend_int(inner_is_left, left ? 1 : 0);
			params = lappend(params, copyObject(outer));
		}
		else
			other_quals = lappend(other_quals, clause);
	}
	if (keycols == NIL)
		return false;

	/*
	 * Costs. The build - the plan of s, hashing and storing its rows, charged
	 * as cost_hashjoin() charges the Hash node - runs once, on the first
	 * call. A lookup takes the rows of one key: the scan's row estimate, since
	 * the parameter filter is part of it.
	 */
	build_cost = scan->subplan->total_cost + scan->subplan->plan_rows *
		(cpu_operator_cost * list_length(keycols) + cpu_tuple_cost);
	cost_qual_eval(&qual_cost, other_quals, root);
	lookup_startup = cpu_operator_cost * list_length(keycols);
	lookup_total = lookup_startup + scan->scan.plan.plan_rows *
		(cpu_tuple_cost + cpu_operator_cost * list_length(keycols) +
		 qual_cost.per_tuple);

	/*
	 * One call runs the upper part over the rows of one key: the plan with
	 * the scan of s and its parameter filter replaced by the lookup.
	 */
	kl_recost_upper(plan, (Plan *) scan, lookup_startup, lookup_total,
					&run_startup, &run_total);

	subplan_costs(splan, plan, run_startup, run_total,
				  &sp_startup_cost, &sp_per_call_cost);
	sp_startup_cost += build_cost;

	/*
	 * If the table won't fit under the memory limit, the build evicts half of
	 * the hash space at a time until it does, and the evicted share of the
	 * calls goes to the fallback. A fallback call scans s for one key, as the
	 * correlated plan does: charge it the plain SubPlan's cost per call.
	 */
	evicted = kl_evicted_share(scan->subplan->plan_rows,
							   scan->subplan->plan_width,
							   list_length(keycols));
	sp_per_call_cost = (1.0 - evicted) * sp_per_call_cost +
		evicted * splan->per_call_cost;

	/*
	 * Unless forced, the KeyedLookup must beat the best of the other
	 * strategies by the margin.
	 */
	kl_cost = sp_startup_cost + calls * sp_per_call_cost;
	if (rival_cost >= 0.0)
	{
		elog(DEBUG1, "keyed lookup for SubPlan %s: %.0f calls, cost %.2f, best other %.2f",
			 splan->plan_name, calls, kl_cost, rival_cost);
		if (kl_cost * keyed_lookup_margin >= rival_cost)
			return false;
	}

	/*
	 * Plan the per-key fallback, used for the keys whose rows didn't fit
	 * under the memory limit.
	 */
	foreach(lc, splan->parParam)
		parParams = bms_add_member(parParams, lfirst_int(lc));
	fallback = kl_plan_fallback(newroot, fallback_query, parParams,
								scan->subplan->targetlist);
	if (fallback == NULL)
		return false;

	/* The scan tuple is the whole row of s */
	foreach(lc, scan->subplan->targetlist)
	{
		TargetEntry *tle = (TargetEntry *) lfirst(lc);

		scan_tlist = lappend(scan_tlist,
							 makeTargetEntry((Expr *) makeVarFromTargetEntry(KL_SOURCE_RTI, tle),
											 tle->resno,
											 tle->resname ? pstrdup(tle->resname) : NULL,
											 false));
	}

	/*
	 * The lookup takes over the filter and the projection of the scan, so the
	 * projection is computed for the rows of the requested key only. The scan
	 * below returns the rows of s as they are.
	 */
	cscan = makeNode(CustomScan);
	cscan->scan.scanrelid = 0;
	cscan->scan.plan.targetlist = scan->scan.plan.targetlist;
	cscan->scan.plan.qual = other_quals;
	cscan->custom_scan_tlist = scan_tlist;
	cscan->custom_plans = list_make2(scan, fallback);
	cscan->custom_exprs = params;
	cscan->custom_private = list_make4(keycols, opnos, collations,
									   inner_is_left);
	cscan->methods = &kl_scan_methods;
	cscan->flags = 0;

	/* The build as the startup cost, like a Hash node; a lookup as the run */
	cscan->scan.plan.startup_cost = build_cost;
	cscan->scan.plan.total_cost = build_cost + lookup_total;
	cscan->scan.plan.plan_rows = scan->scan.plan.plan_rows;
	cscan->scan.plan.plan_width = scan->scan.plan.plan_width;
	cscan->scan.plan.parallel_aware = false;
	cscan->scan.plan.parallel_safe = scan->scan.plan.parallel_safe;

	scan->scan.plan.qual = NIL;
	scan->scan.plan.targetlist = copyObject(scan_tlist);
	scan->scan.plan.startup_cost = scan->subplan->startup_cost;
	scan->scan.plan.total_cost = scan->subplan->total_cost;
	scan->scan.plan.plan_rows = scan->subplan->plan_rows;

	*scanp = (Plan *) cscan;

	/* The rewritten query is now the SubPlan's query */
	lfirst(list_nth_cell(glob->subplans, splan->plan_id - 1)) = plan;
	lfirst(list_nth_cell(glob->subroots, splan->plan_id - 1)) = newroot;
	lfirst(list_nth_cell(glob->subpaths, splan->plan_id - 1)) = best_path;

	/*
	 * The SubPlan's parameters come from the parent level, but the planner
	 * doesn't know newroot uses them: they were already Params, not outer
	 * Vars. Let SS_finalize_plan() accept them.
	 */
	newroot->outer_params = bms_union(newroot->outer_params,
									  subroot->outer_params);

	kl_state->replaced = bms_add_member(kl_state->replaced, splan->plan_id);


	elog(DEBUG1, "keyed lookup serves SubPlan %s (%d key(s)), startup cost %.2f, cost per call %.4f",
		 splan->plan_name, list_length(keycols), sp_startup_cost,
		 sp_per_call_cost);

	return true;
}


/* ----------------------------------------------------------------------------
 * Execution
 * ----------------------------------------------------------------------------
 */

static Node *
kl_create_state(CustomScan *cscan)
{
	KeyedLookupState *kls;

	kls = (KeyedLookupState *) newNode(sizeof(KeyedLookupState),
									   T_CustomScanState);
	kls->css.methods = &kl_exec_methods;
	kls->css.slotOps = &TTSOpsMinimalTuple;
	return (Node *) kls;
}

static void
kl_begin(CustomScanState *node, EState *estate, int eflags)
{
	KeyedLookupState *kls = (KeyedLookupState *) node;
	CustomScan *cscan = (CustomScan *) node->ss.ps.plan;
	List	   *keycols = (List *) linitial(cscan->custom_private);
	List	   *opnos = (List *) lsecond(cscan->custom_private);
	List	   *collations = (List *) lthird(cscan->custom_private);
	List	   *inner_is_left = (List *) lfourth(cscan->custom_private);
	TupleDesc	scandesc = node->ss.ss_ScanTupleSlot->tts_tupleDescriptor;
	int			i;

	kls->nkeys = list_length(keycols);
	kls->keycols = palloc_array(AttrNumber, kls->nkeys);
	kls->inner_is_left = palloc_array(bool, kls->nkeys);
	kls->collations = palloc_array(Oid, kls->nkeys);
	kls->eqfuncs = palloc_array(FmgrInfo, kls->nkeys);
	kls->inner_hash = palloc_array(FmgrInfo, kls->nkeys);
	kls->outer_hash = palloc_array(FmgrInfo, kls->nkeys);
	kls->keylen = palloc_array(int16, kls->nkeys);
	kls->keybyval = palloc_array(bool, kls->nkeys);
	kls->outer_values = palloc_array(Datum, kls->nkeys);

	for (i = 0; i < kls->nkeys; i++)
	{
		Oid			opno = list_nth_oid(opnos, i);
		Oid			lhash;
		Oid			rhash;
		Form_pg_attribute attr;

		kls->keycols[i] = (AttrNumber) list_nth_int(keycols, i);
		kls->inner_is_left[i] = list_nth_int(inner_is_left, i) != 0;
		kls->collations[i] = list_nth_oid(collations, i);

		fmgr_info(get_opcode(opno), &kls->eqfuncs[i]);
		if (!get_op_hash_functions(opno, &lhash, &rhash))
			elog(ERROR, "could not find hash functions for operator %u", opno);
		fmgr_info(kls->inner_is_left[i] ? lhash : rhash, &kls->inner_hash[i]);
		fmgr_info(kls->inner_is_left[i] ? rhash : lhash, &kls->outer_hash[i]);

		if (kls->keycols[i] < 1 || kls->keycols[i] > scandesc->natts)
			elog(ERROR, "keyed lookup key column %d is out of range",
				 kls->keycols[i]);
		attr = TupleDescAttr(scandesc, kls->keycols[i] - 1);
		kls->keylen[i] = attr->attlen;
		kls->keybyval[i] = attr->attbyval;
	}

	kls->source = ExecInitNode((Plan *) linitial(cscan->custom_plans), estate,
							   eflags & ~(EXEC_FLAG_BACKWARD | EXEC_FLAG_MARK));
	kls->fallback = ExecInitNode((Plan *) lsecond(cscan->custom_plans), estate,
								 eflags & ~(EXEC_FLAG_BACKWARD | EXEC_FLAG_MARK));
	node->custom_ps = list_make2(kls->source, kls->fallback);
	kls->mem_limit = (Size) keyed_lookup_mem_limit * 1024;

	kls->param_exprs = ExecInitExprList(cscan->custom_exprs, &node->ss.ps);
	kls->tablecxt = AllocSetContextCreate(CurrentMemoryContext,
										  "KeyedLookup",
										  ALLOCSET_DEFAULT_SIZES);

	/*
	 * The SubPlan runs this node in the per-query context, so anything that
	 * computing keys, hashing or comparing allocates (a computed outer key,
	 * a detoasted value) needs a context of its own to be freed in. The
	 * outer key values must survive the scan of a bucket, which spans
	 * several calls, so the per-tuple context won't do for the lookup.
	 */
	kls->buildcxt = AllocSetContextCreate(CurrentMemoryContext,
										  "KeyedLookup build",
										  ALLOCSET_DEFAULT_SIZES);
	kls->lookupcxt = AllocSetContextCreate(CurrentMemoryContext,
										   "KeyedLookup lookup",
										   ALLOCSET_DEFAULT_SIZES);
}

/* Memory a bucket's row list takes: the header and, once moved out, the cells */
static Size
kl_list_space(List *list)
{
	Size		space;

	if (list == NIL)
		return 0;
	space = GetMemoryChunkSpace(list);
	if (list->elements != list->initial_elements)
		space += GetMemoryChunkSpace(list->elements);
	return space;
}

/*
 * Memory the table takes: the rows we count ourselves, plus all dynahash
 * holds. dynahash keeps removed entries on its freelist and never shrinks its
 * directory or segments, so its share only grows and eviction doesn't
 * release it.
 */
static Size
kl_table_space(KeyedLookupState *kls)
{
	return kls->mem_used + MemoryContextMemAllocated(kls->hashcxt, true);
}

/* Is the key with this hash evicted to the fallback? */
static inline bool
kl_evicted(KeyedLookupState *kls, uint32 hash)
{
	return kls->evict_all || (hash & kls->evict_mask) != 0;
}

/* Memory a stored row takes, as the allocator sees it */
static Size
kl_row_space(KeyedLookupState *kls, KLRow *row)
{
	Size		space = GetMemoryChunkSpace(row) +
		GetMemoryChunkSpace(row->tuple);
	int			i;

	for (i = 0; i < kls->nkeys; i++)
	{
		if (!kls->keybyval[i])
			space += GetMemoryChunkSpace(DatumGetPointer(row->keys[i]));
	}
	return space;
}

/*
 * Evict another half of the hash space: free the rows of the keys whose hash
 * has the next bit set and stop accepting them. The keys that stay keep all
 * their rows, so the table remains exact for them.
 */
static void
kl_evict_half(KeyedLookupState *kls)
{
	HASH_SEQ_STATUS status;
	KLBucket   *bucket;
	uint32		bit = (uint32) 1 << kls->evict_bits;

	kls->evict_bits++;
	kls->evict_mask |= bit;

	/*
	 * With every bit in the mask, the keys with hash 0 would still pass the
	 * mask test. Evict them as well: the table is then empty.
	 */
	if (kls->evict_bits == 32)
		kls->evict_all = true;

	hash_seq_init(&status, kls->table);
	while ((bucket = (KLBucket *) hash_seq_search(&status)) != NULL)
	{
		ListCell   *lc;
		int			i;

		if (!kls->evict_all && (bucket->hash & bit) == 0)
			continue;

		foreach(lc, bucket->rows)
		{
			KLRow	   *row = (KLRow *) lfirst(lc);

			kls->mem_used -= kl_row_space(kls, row);
			kls->rows_stored -= 1;
			kls->rows_skipped += 1;
			pfree(row->tuple);
			for (i = 0; i < kls->nkeys; i++)
			{
				if (!kls->keybyval[i])
					pfree(DatumGetPointer(row->keys[i]));
			}
			pfree(row);
		}
		kls->mem_used -= kl_list_space(bucket->rows);
		list_free(bucket->rows);
		hash_search(kls->table, &bucket->hash, HASH_REMOVE, NULL);
	}
}

/* Run the source plan to completion and hash its rows */
static void
kl_build(KeyedLookupState *kls)
{
	TupleTableSlot *scanslot = kls->css.ss.ss_ScanTupleSlot;
	int			natts = scanslot->tts_tupleDescriptor->natts;
	HASHCTL		ctl;

	ctl.keysize = sizeof(uint32);
	ctl.entrysize = sizeof(KLBucket);
	ctl.hcxt = kls->tablecxt;
	kls->table = hash_create("KeyedLookup", 1024, &ctl,
							 HASH_ELEM | HASH_BLOBS | HASH_CONTEXT);

	/* hash_create() made its private context the newest child of tablecxt */
	kls->hashcxt = kls->tablecxt->firstchild;
	Assert(kls->hashcxt != NULL && strcmp(kls->hashcxt->name, "dynahash") == 0);

	for (;;)
	{
		TupleTableSlot *slot;
		uint32		hash = 0;
		bool		has_null = false;
		MemoryContext oldcxt;
		KLRow	   *row;
		KLBucket   *bucket;
		bool		found;
		int			i;

		CHECK_FOR_INTERRUPTS();

		slot = ExecProcNode(kls->source);
		if (TupIsNull(slot))
			break;
		slot_getallattrs(slot);

		MemoryContextReset(kls->buildcxt);
		oldcxt = MemoryContextSwitchTo(kls->buildcxt);
		if (slot->tts_tupleDescriptor->natts != natts)
			elog(ERROR, "keyed lookup source returned %d columns instead of %d",
				 slot->tts_tupleDescriptor->natts, natts);

		for (i = 0; i < kls->nkeys; i++)
		{
			int			col = kls->keycols[i] - 1;

			/* A strict equality never matches NULL */
			if (slot->tts_isnull[col])
			{
				has_null = true;
				break;
			}
			hash = hash_combine(hash,
								DatumGetUInt32(FunctionCall1Coll(&kls->inner_hash[i],
																 kls->collations[i],
																 slot->tts_values[col])));
		}
		MemoryContextSwitchTo(oldcxt);
		if (has_null)
			continue;

		/* Keys of the evicted part of the hash space go to the fallback */
		if (kl_evicted(kls, hash))
		{
			kls->rows_skipped += 1;
			continue;
		}

		oldcxt = MemoryContextSwitchTo(kls->tablecxt);

		row = palloc(offsetof(KLRow, keys) + kls->nkeys * sizeof(Datum));
		row->tuple = ExecCopySlotMinimalTuple(slot);
		for (i = 0; i < kls->nkeys; i++)
			row->keys[i] = datumCopy(slot->tts_values[kls->keycols[i] - 1],
									 kls->keybyval[i], kls->keylen[i]);

		bucket = (KLBucket *) hash_search(kls->table, &hash, HASH_ENTER, &found);
		if (!found)
			bucket->rows = NIL;

		/* The list may grow: count what it takes after the append */
		kls->mem_used -= kl_list_space(bucket->rows);
		bucket->rows = lappend(bucket->rows, row);
		kls->mem_used += kl_list_space(bucket->rows);

		MemoryContextSwitchTo(oldcxt);
		kls->rows_stored += 1;
		kls->mem_used += kl_row_space(kls, row);

		while (kl_table_space(kls) > kls->mem_limit && kls->evict_bits < 32)
			kl_evict_half(kls);
	}

	kls->built = true;
}

/* Find the bucket for the current parameter values */
static void
kl_start_lookup(KeyedLookupState *kls)
{
	ExprContext *econtext = kls->css.ss.ps.ps_ExprContext;
	uint32		hash = 0;
	KLBucket   *bucket;
	MemoryContext oldcxt;
	ListCell   *lc;
	int			i = 0;

	kls->cur_rows = NIL;
	kls->cur_idx = 0;
	kls->matched = false;
	kls->looked_up = true;
	kls->use_fallback = false;

	/* The previous lookup is over; its key values can go */
	MemoryContextReset(kls->lookupcxt);
	oldcxt = MemoryContextSwitchTo(kls->lookupcxt);

	foreach(lc, kls->param_exprs)
	{
		bool		isnull;

		kls->outer_values[i] = ExecEvalExpr((ExprState *) lfirst(lc),
											econtext, &isnull);
		if (isnull)
		{
			kls->misses++;
			MemoryContextSwitchTo(oldcxt);
			return;
		}
		hash = hash_combine(hash,
							DatumGetUInt32(FunctionCall1Coll(&kls->outer_hash[i],
															 kls->collations[i],
															 kls->outer_values[i])));
		i++;
	}

	MemoryContextSwitchTo(oldcxt);

	/*
	 * A key of the evicted hash space goes to the fallback. Any other key
	 * has all its rows in the table, so no bucket means no rows.
	 */
	if (kl_evicted(kls, hash))
	{
		kls->use_fallback = true;
		kls->fallback_calls++;
		ExecReScan(kls->fallback);
		return;
	}

	bucket = (KLBucket *) hash_search(kls->table, &hash, HASH_FIND, NULL);
	if (bucket != NULL)
		kls->cur_rows = bucket->rows;
	else
		kls->misses++;
}

static bool
kl_row_matches(KeyedLookupState *kls, KLRow *row)
{
	int			i;

	for (i = 0; i < kls->nkeys; i++)
	{
		Datum		left = kls->inner_is_left[i] ? row->keys[i] : kls->outer_values[i];
		Datum		right = kls->inner_is_left[i] ? kls->outer_values[i] : row->keys[i];

		if (!DatumGetBool(FunctionCall2Coll(&kls->eqfuncs[i],
											kls->collations[i],
											left, right)))
			return false;
	}
	return true;
}

static TupleTableSlot *
kl_access(ScanState *ss)
{
	KeyedLookupState *kls = (KeyedLookupState *) ss;

	if (!kls->built)
		kl_build(kls);
	if (!kls->looked_up)
		kl_start_lookup(kls);

	if (kls->use_fallback)
	{
		TupleTableSlot *slot = ExecProcNode(kls->fallback);

		if (TupIsNull(slot))
			return ExecClearTuple(ss->ss_ScanTupleSlot);
		return ExecCopySlot(ss->ss_ScanTupleSlot, slot);
	}

	while (kls->cur_idx < list_length(kls->cur_rows))
	{
		KLRow	   *row = (KLRow *) list_nth(kls->cur_rows, kls->cur_idx++);
		MemoryContext oldcxt = MemoryContextSwitchTo(kls->lookupcxt);
		bool		matches = kl_row_matches(kls, row);

		MemoryContextSwitchTo(oldcxt);
		if (matches)
		{
			if (!kls->matched)
				kls->hits++;
			kls->matched = true;
			return ExecStoreMinimalTuple(row->tuple, ss->ss_ScanTupleSlot,
										 false);
		}
	}

	/* A bucket whose rows all belong to other keys is a miss too */
	if (!kls->matched && kls->cur_rows != NIL)
	{
		kls->misses++;
		kls->cur_rows = NIL;
	}

	return ExecClearTuple(ss->ss_ScanTupleSlot);
}

static bool
kl_recheck(ScanState *ss, TupleTableSlot *slot)
{
	return true;
}

static TupleTableSlot *
kl_exec(CustomScanState *node)
{
	return ExecScan(&node->ss, (ExecScanAccessMtd) kl_access,
					(ExecScanRecheckMtd) kl_recheck);
}

/*
 * The source depends on no parameter, so the table stays valid for the whole
 * query; a rescan only starts a new lookup.
 */
static void
kl_rescan(CustomScanState *node)
{
	KeyedLookupState *kls = (KeyedLookupState *) node;

	kls->looked_up = false;
	/* The fallback reads the parameters; tell it they changed */
	if (node->ss.ps.chgParam != NULL)
		UpdateChangedParamSet(kls->fallback, node->ss.ps.chgParam);
	ExecScanReScan(&node->ss);
}

static void
kl_end(CustomScanState *node)
{
	KeyedLookupState *kls = (KeyedLookupState *) node;

	ExecEndNode(kls->source);
	ExecEndNode(kls->fallback);
	MemoryContextDelete(kls->tablecxt);
	MemoryContextDelete(kls->buildcxt);
	MemoryContextDelete(kls->lookupcxt);
}

static void
kl_explain(CustomScanState *node, List *ancestors, ExplainState *es)
{
	KeyedLookupState *kls = (KeyedLookupState *) node;
	CustomScan *cscan = (CustomScan *) node->ss.ps.plan;
	List	   *context;
	bool		useprefix;
	StringInfoData buf;
	ListCell   *lc;
	int			i = 0;

	useprefix = es->verbose || list_length(es->rtable) > 1;
	context = set_deparse_context_plan(es->deparse_cxt, (Plan *) cscan,
									   ancestors);
	initStringInfo(&buf);
	foreach(lc, cscan->custom_exprs)
	{
		TargetEntry *tle;

		tle = (TargetEntry *) list_nth(cscan->custom_scan_tlist,
									   kls->keycols[i++] - 1);
		if (buf.len > 0)
			appendStringInfoString(&buf, ", ");
		appendStringInfo(&buf, "%s = %s",
						 deparse_expression((Node *) tle->expr, context,
											useprefix, false),
						 deparse_expression((Node *) lfirst(lc), context,
											useprefix, false));
	}
	ExplainPropertyText("Lookup Key", buf.data, es);

	if (es->analyze && kls->built)
	{
		ExplainPropertyFloat("Stored Rows", NULL, kls->rows_stored, 0, es);
		ExplainPropertyInteger("Hits", NULL, (int64) kls->hits, es);
		ExplainPropertyInteger("Misses", NULL, (int64) kls->misses, es);
		if (kls->evict_bits > 0)
		{
			char	   *kept = !kls->evict_all ?
				psprintf("1/%u", (uint32) 1 << kls->evict_bits) :
				pstrdup("none");

			ExplainPropertyText("Kept Hash Space", kept, es);
			ExplainPropertyFloat("Evicted Rows", NULL, kls->rows_skipped, 0, es);
			ExplainPropertyInteger("Fallback Calls", NULL,
								   (int64) kls->fallback_calls, es);
		}
		/* Memory depends on the platform; keep it out of COSTS OFF output */
		if (es->costs)
			ExplainPropertyInteger("Memory Usage", "kB",
								   (int64) ((MemoryContextMemAllocated(kls->tablecxt, true) + 1023) / 1024),
								   es);
	}
}


/* ----------------------------------------------------------------------------
 * Initialisation
 * ----------------------------------------------------------------------------
 */

void
keyed_lookup_init(void)
{
	DefineCustomBoolVariable(EXTENSION_NAME ".keyed_lookup",
							 "Let costing serve correlated SubPlans from a KeyedLookup",
							 "A SubPlan gets a KeyedLookup when it is estimated to be cheaper than the plain SubPlan and than Memoize by pg_middleout.keyed_lookup_margin times.",
							 &enable_keyed_lookup,
							 false,
							 PGC_USERSET,
							 0,
							 NULL,
							 NULL,
							 NULL);

	DefineCustomRealVariable(EXTENSION_NAME ".keyed_lookup_margin",
							 "How many times cheaper than the other strategies a KeyedLookup must be estimated to be chosen",
							 "Keeps the choice to the cases where KeyedLookup wins by far, so the estimate's errors don't matter. Meant for tuning; may go away.",
							 &keyed_lookup_margin,
							 10.0,
							 1.0,
							 1.0e6,
							 PGC_USERSET,
							 GUC_NO_SHOW_ALL | GUC_NOT_IN_SAMPLE,
							 NULL,
							 NULL,
							 NULL);

	DefineCustomBoolVariable(EXTENSION_NAME ".force_keyed_lookup",
							 "Serve every eligible correlated SubPlan from a KeyedLookup",
							 "The scan/join part of the subquery is executed once and hashed by its correlation keys. Memoize, if it takes the SubPlan, goes first; otherwise no costing is done. Meant for testing.",
							 &force_keyed_lookup,
							 false,
							 PGC_SUSET,
							 0,
							 NULL,
							 NULL,
							 NULL);

	DefineCustomIntVariable(EXTENSION_NAME ".keyed_lookup_mem_limit",
							"Memory a KeyedLookup hash table may use",
							"Once the table is full, keys whose rows didn't all fit are served by a per-call scan instead.",
							&keyed_lookup_mem_limit,
							256 * 1024,
							64,
							MAX_KILOBYTES,
							PGC_USERSET,
							GUC_UNIT_KB,
							NULL,
							NULL,
							NULL);

	RegisterCustomScanMethods(&kl_scan_methods);

	prev_planner_hook = planner_hook;
	planner_hook = kl_planner;
}
