
clean:
	rm -rf tmp nohup.out build dist *.egg-info
	mkdir tmp
	find . -name __pycache__ | xargs rm -rf

init: clean
	export PYTHONPATH=/home/dwalton/rubiks-cube/rubiks-cube-NxNxN-solver/:/home/dwalton/rubiks-cube/rubiks-cube-lookup-tables/
	rm -rf venv rubikscubelookuptables/builder-crunch-workq rubikscubelookuptables/compact-center-symmetry-cost rubikscubelookuptables/build-666-lr-oblique-bars rubikscubelookuptables/build-666-lr-oblique-pair rubikscubelookuptables/build-555-lr-joint rubikscubelookuptables/builder-find-new-states utils/pad-lines
	gcc -O3 -o rubikscubelookuptables/builder-crunch-workq rubikscubelookuptables/builder-crunch-workq.c rubikscubelookuptables/ida_search_core.c rubikscubelookuptables/rotate_xxx.c -lm
	gcc -O3 -o rubikscubelookuptables/compact-center-symmetry-cost rubikscubelookuptables/compact-center-symmetry-cost.c
	gcc -O3 -o rubikscubelookuptables/builder-find-new-states rubikscubelookuptables/builder-find-new-states.c
	gcc -O3 -o utils/pad-lines utils/pad-lines.c
	python3 -m venv venv
	@./venv/bin/python3 -m pip install -U pip==26.2.1
	@./venv/bin/python3 -m pip install -r requirements.dev.txt
	@./venv/bin/python3 -m pip install -r requirements.txt
	@./venv/bin/python3 -m pip check

gdb:
	ulimit -c unlimited
	gcc -o rubikscubelookuptables/builder-crunch-workq rubikscubelookuptables/builder-crunch-workq.c rubikscubelookuptables/ida_search_core.c rubikscubelookuptables/rotate_xxx.c -lm --ggdb

# Every python file git knows about: tracked, plus new files that are not ignored.
# This honors .gitignore at every level, which keeps the generated modules named in
# rubikscubelookuptables/.gitignore (builder555ss.py is 61MB) away from the formatters.
FORMAT_FILES = $(shell git ls-files --cached --others --exclude-standard -- '*.py' '*.pyi')

format:
	@./venv/bin/isort $(FORMAT_FILES)
	@./venv/bin/python3 -m black --config=pyproject.toml $(FORMAT_FILES)
	@./venv/bin/python3 -m flake8 --config=.flake8 $(FORMAT_FILES)

# The builder tests all stage intermediate files in ./tmp, so they have to run one
# at a time. Do not add -n/xdist here. Test builds write tables under
# tmp/test-lookup-tables and do not append histogram.txt.
test:
	RUBIKS_LOOKUP_TABLE_DIR=tmp/test-lookup-tables RUBIKS_SKIP_HISTOGRAM=1 ./venv/bin/python3 -m pytest -vv tests/

test-lite:
	RUBIKS_LOOKUP_TABLE_DIR=tmp/test-lookup-tables RUBIKS_SKIP_HISTOGRAM=1 ./venv/bin/python3 -m pytest -vv tests/ -k "not test_build_" --ignore=tests/test_builder_determinism.py

wheel:
	@./venv/bin/python3 setup.py bdist_wheel

333: clean
	./utils/builderui.py Build333MicroPythonPhase1
	./utils/builderui.py Build333MicroPythonPhase2
	./utils/builderui.py Build333MicroPythonPhase2Edges
	./utils/builderui.py Build333MicroPythonPhase2Corners
	./utils/builderui.py Build333MicroPythonPhase3
	./utils/builderui.py Build333MicroPythonPhase3Edges
	./utils/builderui.py Build333MicroPythonPhase3Corners
	./utils/builderui.py Build333MicroPythonPhase4
	./utils/builderui.py Build333MicroPythonPhase4Edges
	./utils/builderui.py Build333MicroPythonPhase4Corners

444-phase1: clean
	./utils/builderui.py Build444AllCentersStageSymmetryRanked
	./utils/builderui.py Build444LRCentersStageRanked
	./utils/builderui.py Build444HighLowEdgesEdgesAllMoves

444-phase2: clean
	./utils/builderui.py Build444Reduce333Centers
	./utils/builderui.py Build444PairAllEdges

444: 444-phase1 444-phase2

555-phase1: clean
	./utils/builderui.py Build555LRCenterStageTCenter
	./utils/builderui.py Build555LRCenterStageXCenter

555-phase2: clean
	./utils/builderui.py Build555FBTCenterStage
	./utils/builderui.py Build555FBXCenterStage

555-phase3: clean
	./utils/builderui.py Build555Phase3LRCenterStage
	./utils/builderui.py Build555EdgeOrientOuterOrbit
	./utils/builderui.py Build555EdgeOrientInnerOrbit

555-phase4: clean
	./utils/builderui.py Build555Phase4

555-phase5: clean
	./utils/builderui.py Build555Phase5Centers
	./utils/builderui.py Build555Phase5FBCentersHighEdgeMidge
	./utils/builderui.py Build555Phase5FBCentersLowEdgeMidge

555-phase6: clean
	./utils/builderui.py Build555PairLastEightEdgesEdgesOnly
	./utils/builderui.py Build555Phase6Centers

555: 555-phase1 555-phase2 555-phase3 555-phase4 555-phase5 555-phase6

# The C table builders below compile against the solver's move code.
SOLVER_NNN := ../rubiks-cube-NxNxN-solver/rubikscubennnsolver

# Symmetry-reduced depth-3 LR oblique bar hash for the low-memory 6x6 phase 2.
# The searcher only loads the file. This target is not part of `make 666`.
666-phase2-lr-bars: rubikscubelookuptables/build-666-lr-oblique-bars
	mkdir -p lookup-tables
	./rubikscubelookuptables/build-666-lr-oblique-bars --threads 10 --depth 3 \
	  --output lookup-tables/lookup-table-6x6x6-phase2-LR-oblique-bars.sym-depth3.hash.bin

rubikscubelookuptables/build-666-lr-oblique-bars: rubikscubelookuptables/build-666-lr-oblique-bars.c $(SOLVER_NNN)/rotate_xxx.c $(SOLVER_NNN)/ida_search_core.c $(SOLVER_NNN)/ida_search_core.h
	gcc -O3 -Wall -Wextra -pthread -o $@ \
	  rubikscubelookuptables/build-666-lr-oblique-bars.c \
	  $(SOLVER_NNN)/rotate_xxx.c \
	  $(SOLVER_NNN)/ida_search_core.c -lm -latomic

# Joint LR t-center + x-center table for the native 5x5 phase 1: 34,519,331,385
# cells, packed to 17,259,665,693 bytes. The build holds one byte per cell, so it
# needs about 36 GB of free RAM. This target is not part of `make 555`, and the
# solver's `make 555-tables` does not build it.
555-lr-joint: rubikscubelookuptables/build-555-lr-joint
	mkdir -p lookup-tables
	./rubikscubelookuptables/build-555-lr-joint \
	  --output lookup-tables/lookup-table-5x5x5-step13-LR-t-x-centers-joint.sym-nibble.bin

rubikscubelookuptables/build-555-lr-joint: rubikscubelookuptables/build-555-lr-joint.c $(SOLVER_NNN)/lr_joint_555.h $(SOLVER_NNN)/rotate_xxx.c $(SOLVER_NNN)/ida_search_core.c $(SOLVER_NNN)/ida_search_core.h
	gcc -O3 -Wall -Wextra -pthread -o $@ \
	  rubikscubelookuptables/build-555-lr-joint.c \
	  $(SOLVER_NNN)/rotate_xxx.c \
	  $(SOLVER_NNN)/ida_search_core.c -lm -latomic

# Joint left + right LR oblique table for the 6x6 phase 2: 33,916,035,311 cells,
# packed two bits per cell to 8,479,012,924 bytes. The build holds one byte per
# cell, so it needs about 35 GB of free RAM. This target is not part of `make 666`.
666-lr-oblique-pair: rubikscubelookuptables/build-666-lr-oblique-pair
	mkdir -p lookup-tables
	./rubikscubelookuptables/build-666-lr-oblique-pair \
	  --output lookup-tables/lookup-table-6x6x6-phase2-LR-oblique-pair.sym-mod3.bin

rubikscubelookuptables/build-666-lr-oblique-pair: rubikscubelookuptables/build-666-lr-oblique-pair.c $(SOLVER_NNN)/lr_oblique_pair_666.h $(SOLVER_NNN)/rotate_xxx.c $(SOLVER_NNN)/ida_search_core.c $(SOLVER_NNN)/ida_search_core.h
	gcc -O3 -Wall -Wextra -pthread -o $@ \
	  rubikscubelookuptables/build-666-lr-oblique-pair.c \
	  $(SOLVER_NNN)/rotate_xxx.c \
	  $(SOLVER_NNN)/ida_search_core.c -lm -latomic

666-phase1:
	./utils/builderui.py Build666Phase1LRInnerXCentersStageBinary --cores 10

666-phase2:
	./utils/builderui.py Build666Phase2UDInnerXCentersStageBinary --cores 10

666-phase2-orbit1:
	./utils/builderui.py Build666Phase2UDInnerXOrbit1Parity --cores 10

666-phase4-orbit0:
	./utils/builderui.py Build666Phase4LeftRightOrbit0Parity --cores 10
	./utils/builderui.py Build666Phase4LeftOuterXOrbit0Parity --cores 10
	./utils/builderui.py Build666Phase4RightOuterXOrbit0Parity --cores 10

666-phase3: clean
	./utils/builderui.py Build666Phase3UDLeftRightObliqueCentersStage
	./utils/builderui.py Build666Phase3UDLeftObliqueOuterXCentersStage
	./utils/builderui.py Build666Phase3UDRightObliqueOuterXCentersStage

666-phase5:
	./utils/builderui.py Build666DaisyAllInnerXPlusUDObliquesCenters
	./utils/builderui.py Build666DaisyAllInnerXPlusLRObliquesCenters
	./utils/builderui.py Build666DaisyAllInnerXPlusFBObliquesCenters

666: 666-phase1 666-phase2 666-phase3 666-phase5

777-phase2: clean
	./utils/builderui.py Build777Phase2UDInnerCentersStage

777-phase2-orbit1:
	./utils/builderui.py Build777Phase2UDInnerCentersOrbit1Parity --cores 10

777-phase5-6-ranked: clean
	./utils/builderui.py Build777Phase56UDLeftRightObliqueCentersStage
	./utils/builderui.py Build777Phase56UDLeftMiddleObliqueCentersStage
	./utils/builderui.py Build777Phase56UDLeftObliqueOuterXCentersStage
	./utils/builderui.py Build777Phase56UDMiddleRightObliqueCentersStage
	./utils/builderui.py Build777Phase56UDRightObliqueOuterXCentersStage
	./utils/builderui.py Build777Phase56UDMiddleObliqueOuterXCentersStage

777-phase5-6-orbit0:
	./utils/builderui.py Build777Phase56UDLeftRightObliqueOrbit0Parity --cores 10
	./utils/builderui.py Build777Phase56UDLeftMiddleObliqueOrbit0Parity --cores 10
	./utils/builderui.py Build777Phase56UDLeftObliqueOuterXOrbit0Parity --cores 10
	./utils/builderui.py Build777Phase56UDMiddleRightObliqueOrbit0Parity --cores 10
	./utils/builderui.py Build777Phase56UDRightObliqueOuterXOrbit0Parity --cores 10
	./utils/builderui.py Build777Phase56UDMiddleObliqueOuterXOrbit0Parity --cores 10

# LR inner-t times LR inner-x. 70^2 = 4,900 bytes, one native goal.
777-daisy-lr-inner:
	./utils/builderui.py Build777DaisyLRInnerCenters --cores 1

# 70 paired-bar goals instead of the two daisy placements. builderui.py wipes
# ./tmp, so the two 70^5 builds have to stay in one recipe.
777-phase8-paired:
	./utils/builderui.py Build777Phase8UDPairedCenters --cores 10
	./utils/builderui.py Build777Phase8FBPairedCenters --cores 10

777-phase8-inner-interaction:
	./utils/builderui.py Build777Phase8InnerInteractionCenters --cores 8

# UD inners native, 70 FB paired-bar goals. Same phase 8 moves as the paired tables.
777-phase8-ud-inner-fb-obliques:
	./utils/builderui.py Build777Phase8UDInnerFBObliquesCenters --cores 10

# FB inners native, 70 UD paired-bar goals.
777-phase8-fb-inner-ud-obliques:
	./utils/builderui.py Build777Phase8FBInnerUDObliquesCenters --cores 10

777-phase8: 777-phase8-paired 777-phase8-inner-interaction 777-phase8-ud-inner-fb-obliques 777-phase8-fb-inner-ud-obliques

# Phase 9 uses the same eight coordinates and goals with every 3-wide move
# removed. Keep these sequential because builderui.py wipes ./tmp.
777-phase9:
	./utils/builderui.py Build777Phase9LRObliqueCenters --cores 10
	./utils/builderui.py Build777Phase9InnerInteractionCenters --cores 10
	./utils/builderui.py Build777Phase9MiddleInteractionCenters --cores 10
	./utils/builderui.py Build777Phase9UDAxisCenters --cores 10
	./utils/builderui.py Build777Phase9FBAxisCenters --cores 10
	./utils/builderui.py Build777Phase9UDObliquesFBEdgesCenters --cores 10
	./utils/builderui.py Build777Phase9FBObliquesUDEdgesCenters --cores 10
	./utils/builderui.py Build777Phase9UDObliquesFBInnerTCenters --cores 10

777: 777-phase2 777-phase5-6-ranked 777-daisy-lr-inner 777-phase8
