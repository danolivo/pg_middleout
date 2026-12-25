/*--------------------------------------------------------------------------------
 * keyed_lookup.c
 *		Replace a correlated SubPlan with a one-pass, hash-keyed lookup.
 *
 * A correlated SubPlan re-executes its plan for every outer row. When the
 * correlation is a set of equalities "inner_expr = outer_var" in the top
 * WHERE of the subquery, the same answers can be computed once: drop those
 * conjuncts, add the inner expressions to the output (and to GROUP BY, if the
 * subquery aggregates), run the resulting uncorrelated query once and put its
 * rows into a hash table keyed by the inner expressions. Each call of the
 * SubPlan then only looks up the rows for the current parameter values.
 *
 * In plan terms the SubPlan keeps pointing to the same plan_id, but the plan
 * there becomes
 *
 *		Custom Scan (KeyedLookup)
 *		  ->  <plan of the decorrelated query>		executed once
 *		  ->  <original correlated plan>			only for a plain aggregate
 *
 * The second child is the original plan. A plain aggregate (no GROUP BY)
 * returns a row even for a key that has no rows: the aggregate over an empty
 * input, such as count(*) = 0. The grouped query has no group for such a key,
 * so on the first miss the original plan is executed once and its answer is
 * cached: with correlation by equalities only, every missing key gets the
 * same one.
 *
 * Locating the original subquery
 * ------------------------------
 * By the time the SubPlan exists, its query has been preprocessed and planned:
 * outer Vars are replaced with Params, inheritance is expanded, sublinks are
 * converted. That tree can't be planned again. So before standard_planner
 * runs, we walk the whole query, find the sublinks that look eligible, and
 * keep a copy of their original subselect. To find that copy again, we stamp
 * the subselect's queryId (unused below the top level) with a tag, and the
 * location of each correlated outer Var with another tag. The planner copies
 * both along, and replace_outer_var() moves the Var's location into the Param
 * it creates, which tells us exactly which SubPlan parameter each correlation
 * clause uses. The tags are removed from the caller's query tree once
 * planning is over.
 *
 * Planning the decorrelated query
 * -------------------------------
 * The decorrelated query is planned as a new RTE_SUBQUERY of the SubPlan's
 * own query level, and its plan is wrapped in a SubqueryScan, as core does
 * for a subquery in FROM. That way set_plan_references() and SS_finalize_plan()
 * process it with its own PlannerInfo and range table.
 *
 * This version applies the node unconditionally, without any costing, when
 * pg_middleout.force_keyed_lookup is on. It is meant for testing.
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

#include "access/htup_details.h"
#include "access/transam.h"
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
#include "parser/parse_clause.h"
#include "rewrite/rewriteManip.h"
#include "utils/datum.h"
#include "utils/guc.h"
#include "utils/hsearch.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/ruleutils.h"
#include "utils/typcache.h"

#include "pg_middleout.h"

/*
 * Tags. A subselect's queryId gets KL_QUERYID_MAGIC in the upper half and a
 * counter in the lower one. Var locations get negative values below -1: every
 * consumer of a location treats a negative one as unknown.
 */
#define KL_QUERYID_MAGIC	UINT64CONST(0x4B4C4F4F00000000)
#define KL_QUERYID_MASK		UINT64CONST(0xFFFFFFFF00000000)
#define KL_LOCATION_MAX		100000000

static bool force_keyed_lookup = false;

static planner_hook_type prev_planner_hook = NULL;

static uint32 kl_query_counter = 0;
static int	kl_location_counter = 0;

/*
 * One correlation clause "inner op outer". 'outer' points into the query tree
 * the clause was taken from.
 */
typedef struct KLKey
{
	Expr	   *inner;			/* expression of the subquery's own level */
	Var		   *outer;			/* the correlated Var, varlevelsup == 1 */
	Oid			opno;			/* hashable, strict equality operator */
	Oid			inputcollid;
	bool		inner_is_left;	/* is 'inner' the left operand? */
} KLKey;

/* What kl_analyze_query() found out about a subquery */
typedef struct KLShape
{
	List	   *keys;			/* KLKeys */
	List	   *rest;			/* the other top-level WHERE conjuncts */
	bool		aggregated;		/* has aggregates, GROUP BY or HAVING */
	bool		plain_agg;		/* aggregated, but without GROUP BY */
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
	List	   *tagged_queries; /* original subselects we stamped */
	List	   *tagged_vars;	/* original Vars we stamped ... */
	List	   *saved_locations;	/* ... and their former locations */
} KLPlanningState;

static KLPlanningState *kl_state = NULL;

/*
 * KeyedLookup nodes whose source plan waits to be initialised, with their
 * EState. Kept in TopMemoryContext.
 */
typedef struct KLPending
{
	struct KeyedLookupState *kls;
	EState	   *estate;
} KLPending;

static List *kl_pending = NIL;
static int	kl_executor_depth = 0;
static ExecutorStart_hook_type prev_ExecutorStart_hook = NULL;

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

typedef enum KLPhase
{
	KL_PHASE_START,				/* parameters not looked up yet */
	KL_PHASE_BUCKET,			/* returning matching rows of a bucket */
	KL_PHASE_MISS,				/* returning the cached miss result */
	KL_PHASE_DONE
} KLPhase;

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
	Plan	   *source_plan;
	int			child_eflags;
	PlanState  *source;			/* the decorrelated plan, see kl_init_source() */
	PlanState  *missplan;		/* the original plan, or NULL */
	TupleTableSlot *buildslot;	/* virtual slot of the output shape */

	MemoryContext tablecxt;
	HTAB	   *table;
	bool		built;
	List	   *miss_rows;		/* MinimalTuples returned for a missing key */
	bool		miss_done;

	KLPhase		phase;
	List	   *cur_rows;
	int			cur_idx;
	bool		matched;

	/* instrumentation */
	double		rows_stored;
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

/*
 * Can evaluating the expression for a row raise an error, or depend on more
 * than the row's values?
 *
 * The decorrelated query evaluates its target list and HAVING for the rows of
 * every key, while the correlated one only does so for the keys it is asked
 * about. SQL guarantees that a target list is only evaluated for rows that
 * pass WHERE, and queries rely on that: in the regression tests, a cast to
 * regclass that fails for a TOAST table name sits in such a target list. So
 * only allow what can't fail: leakproof functions and operators, built-in
 * aggregates and plain structural nodes. WHERE has no such guarantee - the
 * planner orders its clauses by cost - so the remaining WHERE clauses are not
 * checked.
 */
static bool
kl_unsafe_walker(Node *node, void *context)
{
	if (node == NULL)
		return false;

	switch (nodeTag(node))
	{
		case T_List:
		case T_TargetEntry:
		case T_Var:
		case T_Const:
		case T_Param:
		case T_RelabelType:
		case T_BoolExpr:
		case T_NullTest:
		case T_BooleanTest:
		case T_CaseExpr:
		case T_CaseWhen:
		case T_CaseTestExpr:
		case T_CoalesceExpr:
		case T_RowExpr:
		case T_ArrayExpr:
		case T_FieldSelect:
			break;
		case T_Aggref:
			/* Built-in aggregates over safe arguments */
			if (((Aggref *) node)->aggfnoid >= FirstNormalObjectId)
				return true;
			break;
		case T_FuncExpr:
			if (!get_func_leakproof(((FuncExpr *) node)->funcid))
				return true;
			break;
		case T_OpExpr:
		case T_DistinctExpr:
		case T_NullIfExpr:
			set_opfuncid((OpExpr *) node);
			if (!get_func_leakproof(((OpExpr *) node)->opfuncid))
				return true;
			break;
		case T_ScalarArrayOpExpr:
			set_sa_opfuncid((ScalarArrayOpExpr *) node);
			if (!get_func_leakproof(((ScalarArrayOpExpr *) node)->opfuncid))
				return true;
			break;
		default:
			/* Anything else, including sublinks and coercions, may fail */
			return true;
	}

	return expression_tree_walker(node, kl_unsafe_walker, context);
}

static bool
kl_expr_has_outer_refs(Node *node)
{
	KLOuterRefContext context = {0};

	return kl_outer_ref_walker(node, &context);
}

static bool
kl_query_has_outer_refs(Query *query)
{
	KLOuterRefContext context = {0};

	return query_tree_walker(query, kl_outer_ref_walker, &context,
							 QTW_EXAMINE_RTES_BEFORE);
}

static Node *
kl_strip_relabel(Node *node)
{
	while (node && IsA(node, RelabelType))
		node = (Node *) ((RelabelType *) node)->arg;
	return node;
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
	Oid			lhash;
	Oid			rhash;

	if (!IsA(clause, OpExpr))
		return NULL;

	opexpr = (OpExpr *) clause;
	if (list_length(opexpr->args) != 2 || opexpr->opretset)
		return NULL;

	left = (Node *) linitial(opexpr->args);
	right = (Node *) lsecond(opexpr->args);
	sleft = kl_strip_relabel(left);
	sright = kl_strip_relabel(right);

	key = palloc0_object(KLKey);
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

	if (checkExprHasSubLink((Node *) key->inner) ||
		!op_strict(opexpr->opno) ||
		!op_hashjoinable(opexpr->opno, exprType(left)) ||
		!get_op_hash_functions(opexpr->opno, &lhash, &rhash))
	{
		pfree(key);
		return NULL;
	}

	key->opno = opexpr->opno;
	key->inputcollid = opexpr->inputcollid;
	return key;
}

/*
 * Can the subquery be computed once for all values of its correlation keys?
 *
 * Every reference to an upper query level must sit in a top-level WHERE
 * conjunct "inner = outer_var" (see kl_match_key()). Then dropping those
 * conjuncts and keying the output by the inner expressions gives, for each
 * key, exactly the rows the correlated subquery returns. Anything that works
 * across rows of different keys breaks that: LIMIT, DISTINCT, window
 * functions, grouping sets. Aggregation is fine once the keys are added to
 * GROUP BY. Volatile functions would be evaluated a different number of
 * times, so they are out too.
 *
 * The query is not modified.
 */
static bool
kl_analyze_query(Query *query, KLShape *shape)
{
	List	   *conjuncts;
	ListCell   *lc;
	Node	   *saved_quals;
	bool		has_outer_refs;

	memset(shape, 0, sizeof(KLShape));

	if (query->commandType != CMD_SELECT || query->utilityStmt != NULL ||
		query->setOperations != NULL || query->hasWindowFuncs ||
		query->hasTargetSRFs || query->hasRecursive ||
		query->hasModifyingCTE || query->hasForUpdate ||
		query->rowMarks != NIL || query->groupingSets != NIL ||
		query->distinctClause != NIL || query->limitCount != NULL ||
		query->limitOffset != NULL || query->jointree == NULL ||
		query->jointree->quals == NULL)
		return false;

	if (contain_volatile_functions((Node *) query))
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

	/* Nothing but the key clauses may reference an upper level */
	saved_quals = query->jointree->quals;
	query->jointree->quals = shape->rest == NIL ? NULL :
		(Node *) make_ands_explicit(shape->rest);
	has_outer_refs = kl_query_has_outer_refs(query);
	query->jointree->quals = saved_quals;
	if (has_outer_refs)
		return false;

	shape->aggregated = (query->hasAggs || query->groupClause != NIL ||
						 query->havingQual != NULL);
	shape->plain_agg = shape->aggregated && query->groupClause == NIL;

	/*
	 * For a plain aggregate a missing key gets the aggregate over an empty
	 * input. With HAVING, a key whose group HAVING rejects must get no row
	 * instead, and the lookup can't tell the two apart.
	 */
	if (shape->plain_agg && query->havingQual != NULL)
		return false;

	if (kl_unsafe_walker((Node *) query->targetList, NULL) ||
		kl_unsafe_walker(query->havingQual, NULL))
		return false;

	if (shape->aggregated)
	{
		/*
		 * The keys go to GROUP BY, which compares them with the default
		 * equality of their type. It must agree with the correlation
		 * operator, and a nondeterministic collation could merge values
		 * that the operator tells apart.
		 */
		foreach(lc, shape->keys)
		{
			KLKey	   *key = (KLKey *) lfirst(lc);
			Oid			keytype = exprType((Node *) key->inner);
			Oid			keycoll = exprCollation((Node *) key->inner);
			TypeCacheEntry *typentry;

			typentry = lookup_type_cache(keytype, TYPECACHE_EQ_OPR);
			if (!OidIsValid(typentry->eq_opr) ||
				!equality_ops_are_compatible(typentry->eq_opr, key->opno))
				return false;

			if ((OidIsValid(keycoll) && !get_collation_isdeterministic(keycoll)) ||
				(OidIsValid(key->inputcollid) &&
				 !get_collation_isdeterministic(key->inputcollid)))
				return false;
		}
	}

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
		KLKey	   *key = (KLKey *) lfirst(lc);

		state->tagged_vars = lappend(state->tagged_vars, key->outer);
		state->saved_locations = lappend_int(state->saved_locations,
											 key->outer->location);
		key->outer->location = kl_next_location_tag();
	}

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

	if (force_keyed_lookup)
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
 * Plan construction
 * ----------------------------------------------------------------------------
 */

bool
keyed_lookup_enabled(void)
{
	return force_keyed_lookup && kl_state != NULL &&
		kl_state->candidates != NIL;
}

bool
is_keyed_lookup_plan(Plan *plan)
{
	return plan != NULL && IsA(plan, CustomScan) &&
		((CustomScan *) plan)->methods == &kl_scan_methods;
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
	int			paramid;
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
			if (context->paramid >= 0 && context->paramid != param->paramid)
				context->ambiguous = true;
			context->paramid = param->paramid;
		}
		return false;
	}
	if (IsA(node, Query))
		return query_tree_walker((Query *) node, kl_param_walker, context, 0);

	return expression_tree_walker(node, kl_param_walker, context);
}

/*
 * Plan the decorrelated query as a new subquery RTE of 'subroot' and return a
 * SubqueryScan over its plan, or NULL if the result doesn't have the expected
 * shape. In the latter case the RTE stays in the range table unused, which
 * does no harm.
 */
static SubqueryScan *
kl_plan_source(PlannerInfo *subroot, Query *query)
{
	PlannerGlobal *glob = subroot->glob;
	Index		rti = list_length(subroot->parse->rtable) + 1;
	RangeTblEntry *rte;
	RelOptInfo *rel;
	RelOptInfo *final_rel;
	List	   *colnames = NIL;
	List	   *tlist = NIL;
	Plan	   *plan;
	SubqueryScan *scan;
	ListCell   *lc;

	if (rti != subroot->simple_rel_array_size)
		return NULL;

	foreach(lc, query->targetList)
	{
		TargetEntry *tle = (TargetEntry *) lfirst(lc);

		colnames = lappend(colnames,
						   makeString(pstrdup(tle->resname ? tle->resname : "?column?")));
	}

	rte = makeNode(RangeTblEntry);
	rte->rtekind = RTE_SUBQUERY;
	rte->subquery = copyObject(query);
	rte->alias = makeAlias("keyed_lookup", NIL);
	rte->eref = makeAlias("keyed_lookup", colnames);
	rte->lateral = false;
	rte->inh = false;
	rte->inFromCl = false;

	subroot->parse->rtable = lappend(subroot->parse->rtable, rte);
	expand_planner_arrays(subroot, 1);
	subroot->simple_rte_array[rti] = rte;
	rel = build_simple_rel(subroot, rti, NULL);

#if PG_VERSION_NUM >= 190000
	rel->subroot = subquery_planner(glob, query,
									choose_plan_name(glob, "keyed_lookup", false),
									subroot, NULL, false, 0.0, NULL);
#else
	rel->subroot = subquery_planner(glob, query, subroot, false, 0.0, NULL);
#endif

	/* The query is uncorrelated, so it can't have asked for parameters */
	if (subroot->plan_params != NIL)
		elog(ERROR, "decorrelated subquery references an upper query level");

	final_rel = fetch_upper_rel(rel->subroot, UPPERREL_FINAL, NULL);
	plan = create_plan(rel->subroot, final_rel->cheapest_total_path);

	if (list_length(plan->targetlist) != list_length(query->targetList))
		return NULL;

	foreach(lc, plan->targetlist)
	{
		TargetEntry *tle = (TargetEntry *) lfirst(lc);

		tlist = lappend(tlist,
						makeTargetEntry((Expr *) makeVarFromTargetEntry(rti, tle),
										tle->resno,
										tle->resname ? pstrdup(tle->resname) : NULL,
										false));
	}

	scan = makeNode(SubqueryScan);
	scan->scan.plan.targetlist = tlist;
	scan->scan.plan.qual = NIL;
	scan->scan.plan.lefttree = NULL;
	scan->scan.plan.righttree = NULL;
	scan->scan.scanrelid = rti;
	scan->subplan = plan;
	scan->scanstatus = SUBQUERY_SCAN_UNKNOWN;
	scan->scan.plan.startup_cost = plan->startup_cost;
	scan->scan.plan.total_cost = plan->total_cost +
		cpu_tuple_cost * plan->plan_rows;
	scan->scan.plan.plan_rows = plan->plan_rows;
	scan->scan.plan.plan_width = plan->plan_width;
	scan->scan.plan.parallel_aware = false;
	scan->scan.plan.parallel_safe = plan->parallel_safe;

	return scan;
}

/*
 * Replace the plan of a correlated SubPlan with a KeyedLookup, if possible.
 * Returns true if it did.
 */
bool
keyed_lookup_subplan(PlannerInfo *root, SubPlan *splan)
{
	PlannerGlobal *glob = root->glob;
	PlannerInfo *subroot;
	KLCandidate *cand;
	Plan	   *orig_plan;
	Query	   *query;
	KLShape		shape;
	List	   *params = NIL;
	List	   *keycols = NIL;
	List	   *opnos = NIL;
	List	   *collations = NIL;
	List	   *inner_is_left = NIL;
	Bitmapset  *covered = NULL;
	SubqueryScan *source;
	CustomScan *cscan;
	List	   *scan_tlist = NIL;
	List	   *out_tlist = NIL;
	int			ncols_query;
	int			ncols_out;
	ListCell   *lc;
	ListCell   *lc2;
	ListCell   *lc3;
	int			i;

	if (!keyed_lookup_enabled())
		return false;

	if (splan->args == NIL || splan->useHashTable ||
		splan->subLinkType == CTE_SUBLINK)
		return false;

	subroot = (PlannerInfo *) list_nth(glob->subroots, splan->plan_id - 1);
	cand = kl_find_candidate(subroot->parse->queryId);
	if (cand == NULL)
		return false;

	orig_plan = (Plan *) list_nth(glob->subplans, splan->plan_id - 1);
	if (orig_plan == NULL || is_keyed_lookup_plan(orig_plan))
		return false;

	query = copyObject(cand->query);
	if (!kl_analyze_query(query, &shape))
		return false;

	/*
	 * Map each correlation clause to the SubPlan parameter that replaced its
	 * outer Var, and make sure the SubPlan has no other parameters.
	 */
	foreach(lc, shape.keys)
	{
		KLKey	   *key = (KLKey *) lfirst(lc);
		KLParamSearch search = {key->outer->location, -1, false};
		Param	   *param;
		Node	   *arg = NULL;

		kl_param_walker((Node *) subroot->parse, &search);
		if (search.paramid < 0 || search.ambiguous)
			return false;

		forboth(lc2, splan->parParam, lc3, splan->args)
		{
			if (lfirst_int(lc2) == search.paramid)
			{
				arg = (Node *) lfirst(lc3);
				break;
			}
		}
		if (arg == NULL)
			return false;

		param = makeNode(Param);
		param->paramkind = PARAM_EXEC;
		param->paramid = search.paramid;
		param->paramtype = exprType(arg);
		param->paramtypmod = exprTypmod(arg);
		param->paramcollid = exprCollation(arg);
		param->location = -1;
		params = lappend(params, param);
		covered = bms_add_member(covered, search.paramid);
	}
	foreach(lc, splan->parParam)
	{
		if (!bms_is_member(lfirst_int(lc), covered))
			return false;
	}

	/*
	 * The output must have the shape of the original plan. For EXISTS the
	 * planner may have dropped the target list altogether.
	 */
	ncols_query = list_length(query->targetList);
	ncols_out = list_length(orig_plan->targetlist);
	if (ncols_out != 0 && ncols_out != ncols_query)
		return false;

	/* Build the decorrelated query */
	query->jointree->quals = shape.rest == NIL ? NULL :
		(Node *) make_ands_explicit(shape.rest);

	i = 0;
	foreach(lc, shape.keys)
	{
		KLKey	   *key = (KLKey *) lfirst(lc);
		TargetEntry *tle;

		tle = makeTargetEntry((Expr *) copyObject(key->inner),
							  list_length(query->targetList) + 1,
							  psprintf("kl_key%d", ++i),
							  false);
		query->targetList = lappend(query->targetList, tle);

		if (shape.aggregated)
		{
			Oid			keytype = exprType((Node *) key->inner);
			TypeCacheEntry *typentry;
			SortGroupClause *sgc;

			typentry = lookup_type_cache(keytype,
										 TYPECACHE_EQ_OPR | TYPECACHE_LT_OPR |
										 TYPECACHE_HASH_PROC);
			sgc = makeNode(SortGroupClause);
			sgc->tleSortGroupRef = assignSortGroupRef(tle, query->targetList);
			sgc->eqop = typentry->eq_opr;
			sgc->sortop = typentry->lt_opr;
			sgc->nulls_first = false;
			sgc->hashable = OidIsValid(typentry->hash_proc) &&
				op_hashjoinable(typentry->eq_opr, keytype);
			query->groupClause = lappend(query->groupClause, sgc);
		}

		keycols = lappend_int(keycols, tle->resno);
		opnos = lappend_oid(opnos, key->opno);
		collations = lappend_oid(collations, key->inputcollid);
		inner_is_left = lappend_int(inner_is_left, key->inner_is_left ? 1 : 0);
	}

	source = kl_plan_source(subroot, query);
	if (source == NULL)
		return false;

	/* Output columns and keys must have the types we expect */
	for (i = 0; i < ncols_out; i++)
	{
		TargetEntry *otle = (TargetEntry *) list_nth(orig_plan->targetlist, i);
		TargetEntry *stle = (TargetEntry *) list_nth(source->subplan->targetlist, i);

		if (exprType((Node *) otle->expr) != exprType((Node *) stle->expr))
			return false;
	}
	i = 0;
	foreach(lc, shape.keys)
	{
		KLKey	   *key = (KLKey *) lfirst(lc);
		TargetEntry *stle;

		stle = (TargetEntry *) list_nth(source->subplan->targetlist,
										list_nth_int(keycols, i++) - 1);
		if (exprType((Node *) stle->expr) != exprType((Node *) key->inner))
			return false;
	}

	/* Don't make a parallel-safe SubPlan parallel-unsafe */
	if (orig_plan->parallel_safe && !source->scan.plan.parallel_safe)
		return false;

	/*
	 * The output columns are the first columns of the decorrelated query.
	 * Describe them with Vars of its RTE rather than with copies of the
	 * original target list: that one may hold Params that are only valid
	 * inside the original plan, such as the outputs of its own initPlans.
	 */
	for (i = 0; i < ncols_out; i++)
	{
		TargetEntry *otle = (TargetEntry *) list_nth(orig_plan->targetlist, i);
		Var		   *var;

		var = makeVar(source->scan.scanrelid, i + 1,
					  exprType((Node *) otle->expr),
					  exprTypmod((Node *) otle->expr),
					  exprCollation((Node *) otle->expr),
					  0);
		scan_tlist = lappend(scan_tlist,
							 makeTargetEntry((Expr *) var, i + 1,
											 otle->resname ? pstrdup(otle->resname) : NULL,
											 false));
		out_tlist = lappend(out_tlist,
							makeTargetEntry((Expr *) copyObject(var), i + 1,
											otle->resname ? pstrdup(otle->resname) : NULL,
											otle->resjunk));
	}

	cscan = makeNode(CustomScan);
	cscan->scan.scanrelid = 0;
	cscan->scan.plan.targetlist = out_tlist;
	cscan->custom_scan_tlist = scan_tlist;
	cscan->custom_plans = list_make1(source);
	if (shape.plain_agg)
	{
		/*
		 * The original plan becomes a child, but its initPlans (for example,
		 * those of a min/max aggregate) can only be attached to the top of a
		 * query level: finalize_plan() expects a child's params to be valid
		 * at its parent. Move them up to the new top.
		 */
		cscan->scan.plan.initPlan = orig_plan->initPlan;
		orig_plan->initPlan = NIL;
		cscan->custom_plans = lappend(cscan->custom_plans, orig_plan);
	}
	cscan->custom_exprs = params;
	cscan->custom_private = list_make5(keycols, opnos, collations,
									   inner_is_left,
									   makeInteger(shape.plain_agg ? 1 : 0));
	cscan->methods = &kl_scan_methods;
	cscan->flags = 0;

	cscan->scan.plan.startup_cost = source->scan.plan.total_cost;
	cscan->scan.plan.total_cost = cscan->scan.plan.startup_cost +
		cpu_operator_cost * list_length(shape.keys) + cpu_tuple_cost;
	cscan->scan.plan.plan_rows = orig_plan->plan_rows;
	cscan->scan.plan.plan_width = orig_plan->plan_width;
	cscan->scan.plan.parallel_aware = false;
	cscan->scan.plan.parallel_safe = orig_plan->parallel_safe;

	lfirst(list_nth_cell(glob->subplans, splan->plan_id - 1)) = cscan;

	elog(DEBUG1, "keyed lookup replaced SubPlan %s (%d key(s), %s)",
		 splan->plan_name, list_length(shape.keys),
		 shape.plain_agg ? "plain aggregate" :
		 shape.aggregated ? "grouped" : "not aggregated");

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
	bool		has_missplan = intVal(list_nth(cscan->custom_private, 4)) != 0;
	int			child_eflags = eflags & ~(EXEC_FLAG_BACKWARD | EXEC_FLAG_MARK);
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

	/* The source plan is initialised later, see kl_init_source() */
	kls->source_plan = (Plan *) linitial(cscan->custom_plans);
	kls->child_eflags = child_eflags;
	node->custom_ps = NIL;
	if (has_missplan)
	{
		kls->missplan = ExecInitNode((Plan *) lsecond(cscan->custom_plans),
									 estate, child_eflags);
		node->custom_ps = lappend(node->custom_ps, kls->missplan);
	}

	for (i = 0; i < kls->nkeys; i++)
	{
		Oid			opno = list_nth_oid(opnos, i);
		Oid			lhash;
		Oid			rhash;

		kls->keycols[i] = (AttrNumber) list_nth_int(keycols, i);
		kls->inner_is_left[i] = list_nth_int(inner_is_left, i) != 0;
		kls->collations[i] = list_nth_oid(collations, i);

		fmgr_info(get_opcode(opno), &kls->eqfuncs[i]);
		if (!get_op_hash_functions(opno, &lhash, &rhash))
			elog(ERROR, "could not find hash functions for operator %u", opno);
		fmgr_info(kls->inner_is_left[i] ? lhash : rhash, &kls->inner_hash[i]);
		fmgr_info(kls->inner_is_left[i] ? rhash : lhash, &kls->outer_hash[i]);
	}

	kls->param_exprs = ExecInitExprList(cscan->custom_exprs, &node->ss.ps);
	kls->buildslot =
		ExecInitExtraTupleSlot(estate,
							   node->ss.ss_ScanTupleSlot->tts_tupleDescriptor,
							   &TTSOpsVirtual);
	kls->tablecxt = AllocSetContextCreate(CurrentMemoryContext,
										  "KeyedLookup",
										  ALLOCSET_DEFAULT_SIZES);
	kls->phase = KL_PHASE_START;

	/* Ask kl_ExecutorStart() to initialise the source */
	{
		MemoryContext oldcxt = MemoryContextSwitchTo(TopMemoryContext);
		KLPending  *pending = palloc_object(KLPending);

		pending->kls = kls;
		pending->estate = estate;
		kl_pending = lappend(kl_pending, pending);
		MemoryContextSwitchTo(oldcxt);
	}
}

/*
 * Initialise the source plan.
 *
 * It can't be done in kl_begin(). The executor initialises subplans in
 * plan_id order, and the decorrelated query was planned after the SubPlan
 * this node serves, so the subplans and CTEs of the decorrelated query have
 * higher plan_ids and don't exist yet when this node is initialised. They do
 * once ExecutorStart is over, which is when kl_ExecutorStart() calls this.
 * kl_access() and kl_explain() call it too, for an EState that ExecutorStart
 * didn't create, such as the one of an EvalPlanQual recheck.
 */
static void
kl_init_source(KeyedLookupState *kls)
{
	EState	   *estate = kls->css.ss.ps.state;
	MemoryContext oldcxt;
	TupleDesc	srcdesc;
	int			i;

	if (kls->source != NULL)
		return;

	oldcxt = MemoryContextSwitchTo(estate->es_query_cxt);

	kls->source = ExecInitNode(kls->source_plan, estate, kls->child_eflags);
	kls->css.custom_ps = lcons(kls->source, kls->css.custom_ps);

	srcdesc = ExecGetResultType(kls->source);
	if (kls->css.ss.ss_ScanTupleSlot->tts_tupleDescriptor->natts > srcdesc->natts)
		elog(ERROR, "keyed lookup source has fewer columns than its output");

	for (i = 0; i < kls->nkeys; i++)
	{
		Form_pg_attribute attr;

		if (kls->keycols[i] < 1 || kls->keycols[i] > srcdesc->natts)
			elog(ERROR, "keyed lookup key column %d is out of range",
				 kls->keycols[i]);
		attr = TupleDescAttr(srcdesc, kls->keycols[i] - 1);
		kls->keylen[i] = attr->attlen;
		kls->keybyval[i] = attr->attbyval;
	}

	MemoryContextSwitchTo(oldcxt);
}

static void
kl_forget_pending(KeyedLookupState *kls)
{
	ListCell   *lc;

	foreach(lc, kl_pending)
	{
		KLPending  *pending = (KLPending *) lfirst(lc);

		if (kls == NULL || pending->kls == kls)
		{
			kl_pending = foreach_delete_current(kl_pending, lc);
			pfree(pending);
		}
	}
}

static void
kl_ExecutorStart(QueryDesc *queryDesc, int eflags)
{
	/*
	 * Outside of any ExecutorStart, entries can only be leftovers of an
	 * aborted start or of an EState that ExecutorStart didn't create; drop
	 * them before their EState's address can be reused.
	 */
	if (kl_executor_depth == 0)
		kl_forget_pending(NULL);

	kl_executor_depth++;
	PG_TRY();
	{
		ListCell   *lc;

		if (prev_ExecutorStart_hook)
			prev_ExecutorStart_hook(queryDesc, eflags);
		else
			standard_ExecutorStart(queryDesc, eflags);

		foreach(lc, kl_pending)
		{
			KLPending  *pending = (KLPending *) lfirst(lc);

			if (pending->estate != queryDesc->estate)
				continue;

			kl_init_source(pending->kls);
			kl_pending = foreach_delete_current(kl_pending, lc);
			pfree(pending);
		}
	}
	PG_FINALLY();
	{
		kl_executor_depth--;
	}
	PG_END_TRY();
}

/* Run the decorrelated plan to completion and hash its rows */
static void
kl_build(KeyedLookupState *kls)
{
	int			ncols = kls->buildslot->tts_tupleDescriptor->natts;
	HASHCTL		ctl;

	ctl.keysize = sizeof(uint32);
	ctl.entrysize = sizeof(KLBucket);
	ctl.hcxt = kls->tablecxt;
	kls->table = hash_create("KeyedLookup", 1024, &ctl,
							 HASH_ELEM | HASH_BLOBS | HASH_CONTEXT);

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
		if (has_null)
			continue;

		ExecClearTuple(kls->buildslot);
		memcpy(kls->buildslot->tts_values, slot->tts_values,
			   ncols * sizeof(Datum));
		memcpy(kls->buildslot->tts_isnull, slot->tts_isnull,
			   ncols * sizeof(bool));
		ExecStoreVirtualTuple(kls->buildslot);

		oldcxt = MemoryContextSwitchTo(kls->tablecxt);

		row = palloc(offsetof(KLRow, keys) + kls->nkeys * sizeof(Datum));
		row->tuple = ExecCopySlotMinimalTuple(kls->buildslot);
		for (i = 0; i < kls->nkeys; i++)
			row->keys[i] = datumCopy(slot->tts_values[kls->keycols[i] - 1],
									 kls->keybyval[i], kls->keylen[i]);

		bucket = (KLBucket *) hash_search(kls->table, &hash, HASH_ENTER, &found);
		if (!found)
			bucket->rows = NIL;
		bucket->rows = lappend(bucket->rows, row);

		MemoryContextSwitchTo(oldcxt);
		kls->rows_stored += 1;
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
	ListCell   *lc;
	int			i = 0;

	kls->cur_rows = NIL;
	kls->cur_idx = 0;
	kls->matched = false;
	kls->phase = KL_PHASE_BUCKET;

	foreach(lc, kls->param_exprs)
	{
		bool		isnull;

		kls->outer_values[i] = ExecEvalExpr((ExprState *) lfirst(lc),
											econtext, &isnull);
		if (isnull)
			return;				/* no bucket: a miss */
		hash = hash_combine(hash,
							DatumGetUInt32(FunctionCall1Coll(&kls->outer_hash[i],
															 kls->collations[i],
															 kls->outer_values[i])));
		i++;
	}

	bucket = (KLBucket *) hash_search(kls->table, &hash, HASH_FIND, NULL);
	if (bucket != NULL)
		kls->cur_rows = bucket->rows;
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

/* Execute the original plan once and keep its rows for every missing key */
static void
kl_compute_miss(KeyedLookupState *kls)
{
	for (;;)
	{
		TupleTableSlot *slot = ExecProcNode(kls->missplan);
		MemoryContext oldcxt;

		if (TupIsNull(slot))
			break;

		oldcxt = MemoryContextSwitchTo(kls->tablecxt);
		kls->miss_rows = lappend(kls->miss_rows,
								 ExecCopySlotMinimalTuple(slot));
		MemoryContextSwitchTo(oldcxt);
	}
	kls->miss_done = true;
}

static MinimalTuple
kl_next_tuple(KeyedLookupState *kls)
{
	if (kls->phase == KL_PHASE_BUCKET)
	{
		while (kls->cur_idx < list_length(kls->cur_rows))
		{
			KLRow	   *row = (KLRow *) list_nth(kls->cur_rows, kls->cur_idx++);

			if (kl_row_matches(kls, row))
			{
				if (!kls->matched)
					kls->hits++;
				kls->matched = true;
				return row->tuple;
			}
		}

		if (kls->matched || kls->missplan == NULL)
		{
			if (!kls->matched)
				kls->misses++;
			kls->phase = KL_PHASE_DONE;
			return NULL;
		}

		kls->misses++;
		if (!kls->miss_done)
			kl_compute_miss(kls);
		kls->phase = KL_PHASE_MISS;
		kls->cur_rows = kls->miss_rows;
		kls->cur_idx = 0;
	}

	if (kls->phase == KL_PHASE_MISS)
	{
		if (kls->cur_idx < list_length(kls->cur_rows))
			return (MinimalTuple) list_nth(kls->cur_rows, kls->cur_idx++);
		kls->phase = KL_PHASE_DONE;
	}

	return NULL;
}

static TupleTableSlot *
kl_access(ScanState *ss)
{
	KeyedLookupState *kls = (KeyedLookupState *) ss;
	MinimalTuple tuple;

	if (!kls->built)
	{
		kl_init_source(kls);
		kl_build(kls);
	}
	if (kls->phase == KL_PHASE_START)
		kl_start_lookup(kls);

	tuple = kl_next_tuple(kls);
	if (tuple == NULL)
		return ExecClearTuple(ss->ss_ScanTupleSlot);

	return ExecStoreMinimalTuple(tuple, ss->ss_ScanTupleSlot, false);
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
 * The table depends on nothing that can change during the query, so a rescan
 * only starts a new lookup.
 */
static void
kl_rescan(CustomScanState *node)
{
	KeyedLookupState *kls = (KeyedLookupState *) node;

	kls->phase = KL_PHASE_START;
	ExecScanReScan(&node->ss);
}

static void
kl_end(CustomScanState *node)
{
	KeyedLookupState *kls = (KeyedLookupState *) node;

	kl_forget_pending(kls);
	if (kls->source)
		ExecEndNode(kls->source);
	if (kls->missplan)
		ExecEndNode(kls->missplan);
	MemoryContextDelete(kls->tablecxt);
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

	/* Make sure EXPLAIN shows the source plan */
	kl_init_source(kls);

	useprefix = es->verbose || list_length(es->rtable) > 1;
	context = set_deparse_context_plan(es->deparse_cxt, (Plan *) cscan,
									   ancestors);
	initStringInfo(&buf);
	foreach(lc, cscan->custom_exprs)
	{
		if (buf.len > 0)
			appendStringInfoString(&buf, ", ");
		appendStringInfoString(&buf,
							   deparse_expression((Node *) lfirst(lc), context,
												  useprefix, false));
	}
	ExplainPropertyText("Lookup Key", buf.data, es);
	ExplainPropertyText("Miss Result",
						list_length(cscan->custom_plans) > 1 ?
						"evaluate subplan once" : "empty",
						es);

	if (es->analyze && kls->built)
	{
		ExplainPropertyFloat("Stored Rows", NULL, kls->rows_stored, 0, es);
		ExplainPropertyInteger("Hits", NULL, (int64) kls->hits, es);
		ExplainPropertyInteger("Misses", NULL, (int64) kls->misses, es);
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
	DefineCustomBoolVariable(EXTENSION_NAME ".force_keyed_lookup",
							 "Replace every eligible correlated SubPlan with a KeyedLookup",
							 "The subquery is decorrelated, executed once and hashed by its correlation keys. No costing is done; meant for testing.",
							 &force_keyed_lookup,
							 false,
							 PGC_SUSET,
							 0,
							 NULL,
							 NULL,
							 NULL);

	RegisterCustomScanMethods(&kl_scan_methods);

	prev_planner_hook = planner_hook;
	planner_hook = kl_planner;

	prev_ExecutorStart_hook = ExecutorStart_hook;
	ExecutorStart_hook = kl_ExecutorStart;
}
