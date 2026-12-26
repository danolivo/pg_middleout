/*--------------------------------------------------------------------------------
 * pg_middleout.h
 *		Declarations shared between the pg_middleout modules.
 *
 * Copyright (c) 2026, Andrei Lepikhov
 *
 * Released under the MIT License; see the LICENSE file in this directory for
 * the full text.
 *
 * IDENTIFICATION
 *	  contrib/pg_middleout/pg_middleout.h
 *--------------------------------------------------------------------------------
 */
#ifndef PG_MIDDLEOUT_H
#define PG_MIDDLEOUT_H

#include "nodes/pathnodes.h"
#include "nodes/plannodes.h"
#include "nodes/primnodes.h"

#define	EXTENSION_NAME	"pg_middleout"

/* pg_middleout.c */
extern void subplan_costs(SubPlan *splan, Plan *plan,
						  Cost run_startup, Cost run_total,
						  Cost *startup_cost, Cost *per_call_cost);

/* keyed_lookup.c */
extern void keyed_lookup_init(void);
extern bool keyed_lookup_enabled(void);
extern bool keyed_lookup_forced(void);
extern bool keyed_lookup_done(SubPlan *splan);
extern bool keyed_lookup_subplan(PlannerInfo *root, SubPlan *splan,
								 double calls, Cost rival_cost);

#endif							/* PG_MIDDLEOUT_H */
