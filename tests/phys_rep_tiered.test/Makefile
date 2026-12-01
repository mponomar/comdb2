ifeq ($(TESTSROOTDIR),)
  include ../testcase.mk
else
  include $(TESTSROOTDIR)/testcase.mk
endif
export CHECK_DB_AT_FINISH=0
ifeq ($(TEST_TIMEOUT),)
	export TEST_TIMEOUT=55m
endif
# ~45 scenarios in one test: it needs more than the suite's usual cap (MAX_TEST_TIMEOUT, see runtestcase).
# The *.testopts variants (phys_rep_tiered_*_generated) copy this Makefile, so they get it too.
export TEST_TIMEOUT_CAP=50m

