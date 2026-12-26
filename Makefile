# contrib/pg_middleout/Makefile

MODULE_big = pg_middleout
OBJS = pg_middleout.o keyed_lookup.o

REGRESS = memoize_subplan memoize_costing memoize_calls keyed_lookup keyed_lookup_costing

ifdef USE_PGXS
PG_CONFIG = pg_config
PGXS := $(shell $(PG_CONFIG) --pgxs)
include $(PGXS)
else
subdir = contrib/pg_middleout
top_builddir = ../..
include $(top_builddir)/src/Makefile.global
include $(top_srcdir)/contrib/contrib-global.mk
endif
