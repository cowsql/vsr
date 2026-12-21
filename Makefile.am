ACLOCAL_AMFLAGS = -I m4

AM_CPPFLAGS = -I$(top_srcdir)/include -I$(top_srcdir)/src -I$(top_srcdir)/tests
# For the tests; the library sets its own below.
AM_CFLAGS = $(VSR_CFLAGS) $(VSR_INSTRUMENT_CFLAGS) $(VSR_PROGRAM_OPT)
AM_LDFLAGS = $(VSR_LDFLAGS) $(VSR_INSTRUMENT_LDFLAGS)

# One static library holds the core, the I/O layer, the simulation and the
# client bookkeeping; it depends on libc alone.
lib_LIBRARIES = src/libvsr.a
LIBVSR = src/libvsr.a
src_libvsr_a_CFLAGS = $(VSR_CFLAGS) $(VSR_INSTRUMENT_CFLAGS) $(VSR_LIBRARY_OPT)
include_HEADERS = include/vsr.h include/vsr-io.h include/vsr-sim.h \
  include/vsr-client.h
pkgconfigdir = $(libdir)/pkgconfig
pkgconfig_DATA = vsr.pc
# The replication core (src/*.c): no dependency beyond mem* functions.
src_libvsr_a_SOURCES = \
  src/checked.c src/checked.h src/objects.c src/objects.h \
  src/validate.c src/validate.h src/core.c src/owned.c src/internal.h \
  src/protocol.c src/protocol.h src/extension.c src/extension.h \
  src/transition.c src/transition.h src/checkpoint.c src/checkpoint.h \
  src/epochs.c src/epochs.h src/reads.c src/reads.h src/shapes.h src/jepsen-trace.h
# The I/O layer, in the module order of docs/design/io/overview.md: sans-IO
# planners, the engine, and the borrowed-ring kit under src/io; the simulated
# world under src/sim; the client bookkeeping under src/client.
src_libvsr_a_SOURCES += src/io/crc32c.c src/io/crc32c.h src/io/cursor.c \
  src/io/codec.c src/io/pool.c src/io/slots.c src/io/deadline.c \
  src/io/link.c src/io/stream.c src/io/store.c src/io/snapshot.c \
  src/io/engine.c src/io/replica.c src/io/loop.c \
  src/client/client.c \
  src/io/uring.c src/sim/world.c src/sim/net.c src/sim/disk.c \
  src/sim/exec.c
# Private headers of the I/O layer, the interfaces its modules implement
# (docs/design/io/overview.md), and of the simulation (docs/design/sim.md).
# src/io/uapi/io_uring.h and src/io/uapi/io_uring/zcrx.h are Linux 7.2.6's
# io_uring UAPI headers, vendored with one include redirected
# (src/io/uapi/README.md).
src_libvsr_a_SOURCES += src/io/cursor.h src/io/wire.h src/io/codec.h \
  src/io/pool.h src/io/slots.h src/io/deadline.h src/io/link.h \
  src/io/stream.h src/io/store.h src/io/snapshot.h src/io/engine.h \
  src/io/errors.h src/io/tcp.h src/io/uring.h src/io/uapi/io_uring.h \
  src/io/uapi/io_uring/zcrx.h src/sim/sim.h
noinst_HEADERS = tests/lib/check.h

UNIT_TESTS = tests/unit/checked tests/unit/objects tests/unit/random tests/unit/memory \
  tests/unit/validate tests/unit/runtime tests/unit/reads tests/unit/memory_watch
UNIT_TESTS += tests/unit/descriptors tests/unit/layout tests/unit/inline_members \
  tests/unit/memory_cluster
UNIT_TESTS += tests/unit/crc32c tests/unit/cursor tests/unit/codec \
  tests/unit/pool tests/unit/slots tests/unit/deadline tests/unit/client \
  tests/unit/uring_translate tests/unit/sim_world tests/unit/engine_tables \
  tests/unit/faulty_executor tests/unit/link tests/unit/store tests/unit/stream \
  tests/unit/snapshot tests/unit/engine tests/unit/linearize
INTEGRATION_TESTS = tests/integration/replication tests/integration/normal_contract \
  tests/integration/reads tests/integration/checkpoints tests/integration/epochs
INTEGRATION_TESTS += tests/integration/lifecycle tests/integration/transitions \
  tests/integration/audit tests/integration/transfer_audit \
  tests/integration/api_contract
INTEGRATION_TESTS += tests/integration/failures tests/integration/view_change_edges \
  tests/integration/offers tests/integration/capture tests/integration/clients \
  tests/integration/room tests/integration/full_log
INTEGRATION_TESTS += tests/integration/uring_smoke tests/integration/uring_shared \
  tests/integration/uring_refusals tests/integration/executor_conformance
INTEGRATION_TESTS += tests/integration/engine tests/integration/streams \
  tests/integration/snapshots tests/integration/crash_points \
  tests/integration/restart tests/integration/uring_faults \
  tests/integration/log_room tests/integration/full_disk \
  tests/integration/kernel_refusals tests/integration/kv_world
REGRESSION_TESTS = tests/regression/trim_resend \
  tests/regression/recovery_coverage tests/regression/transfer_anchor \
  tests/regression/transfer_skips_committed \
  tests/regression/witness_prefix tests/regression/boundary_from_view_change \
  tests/regression/review_epoch_recovery_vote tests/regression/learner_restart \
  tests/regression/learner_follows tests/regression/epoch_announcement_recovery \
  tests/regression/api_init_out tests/regression/pressure_reload \
  tests/regression/anchor_behind_applied tests/regression/reply_restore \
  tests/regression/restore_client_load \
  tests/regression/next_epoch_before_steady \
  tests/regression/stranded_handoff tests/regression/skipped_removal \
  tests/regression/restart_seed \
  tests/regression/recovery_into_handoff tests/regression/view_change_minimum \
  tests/regression/lagging_reload tests/regression/load_across_epochs \
  tests/regression/check_epoch_in_handoff \
  tests/regression/dead_backup_apply \
  tests/regression/held_store_deadline tests/regression/compare_load_order \
  tests/regression/completion_priority tests/regression/kv_small_replies \
  tests/regression/partition_heal \
  tests/regression/late_vote tests/regression/recovery_before_boundary \
  tests/regression/admitted_recovery tests/regression/witness_recovery \
  tests/regression/handoff_refuses_discovery \
  tests/regression/donor_changes_view tests/regression/promoted_witness \
  tests/regression/stuck_backup_messages \
  tests/regression/witness_stale_anchor \
  tests/regression/restart_without_refill tests/regression/called_view \
  tests/regression/waiting_status tests/regression/stuck_disk \
  tests/regression/primary_store_bytes \
  tests/regression/matching_retry_after_eviction \
  tests/regression/covered_request_route \
  tests/regression/limit_from_deposed_primary \
  tests/regression/fence_before_normal tests/regression/called_catchup \
  tests/regression/hard_state_continues \
  tests/regression/recovery_below_view \
  tests/regression/commit_before_start_view \
  tests/regression/seeded_recovery tests/regression/demoted_before_installed
FUZZY_TESTS = tests/fuzzy/cluster tests/fuzzy/cluster_extended \
  tests/fuzzy/cluster_late_votes tests/fuzzy/cluster_late_membership \
  tests/fuzzy/cluster_room tests/fuzzy/iocluster
WALKTHROUGH_TESTS = tests/walkthroughs/replication \
  tests/walkthroughs/failover tests/walkthroughs/checkpoint \
  tests/walkthroughs/epochs tests/walkthroughs/reads \
  tests/walkthroughs/witness
# Reproductions of open safety bugs found in review go here; they turn into
# XPASS once the core is fixed and then move to the ordinary regressions.
XFAIL_TESTS =
check_PROGRAMS = $(UNIT_TESTS) $(INTEGRATION_TESTS) $(REGRESSION_TESTS) \
  $(FUZZY_TESTS) $(WALKTHROUGH_TESTS)
tests_unit_checked_SOURCES = tests/unit/checked.c
tests_unit_checked_LDADD = $(LIBVSR)
tests_unit_objects_SOURCES = tests/unit/objects.c
tests_unit_objects_LDADD = $(LIBVSR)
tests_unit_random_SOURCES = tests/unit/random.c tests/lib/random.c tests/lib/random.h
tests_unit_memory_SOURCES = tests/unit/memory.c tests/lib/memory.c tests/lib/memory.h
tests_unit_memory_watch_SOURCES = tests/unit/memory_watch.c tests/lib/memory.c tests/lib/memory.h
tests_unit_validate_SOURCES = tests/unit/validate.c
tests_unit_validate_LDADD = $(LIBVSR)
tests_unit_runtime_SOURCES = tests/unit/runtime.c
tests_unit_runtime_LDADD = $(LIBVSR)
tests_unit_reads_SOURCES = tests/unit/reads.c
tests_unit_reads_LDADD = $(LIBVSR)
tests_unit_descriptors_SOURCES = tests/unit/descriptors.c
tests_unit_descriptors_LDADD = $(LIBVSR)
tests_unit_layout_SOURCES = tests/unit/layout.c
tests_unit_layout_LDADD = $(LIBVSR)
tests_unit_inline_members_SOURCES = tests/unit/inline_members.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_unit_inline_members_LDADD = $(LIBVSR)
tests_unit_memory_cluster_SOURCES = tests/unit/memory_cluster.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_unit_memory_cluster_LDADD = $(LIBVSR)
tests_unit_crc32c_SOURCES = tests/unit/crc32c.c tests/lib/random.c tests/lib/random.h
tests_unit_crc32c_LDADD = $(LIBVSR)
tests_unit_cursor_SOURCES = tests/unit/cursor.c
tests_unit_cursor_LDADD = $(LIBVSR)
tests_unit_codec_SOURCES = tests/unit/codec.c tests/lib/random.c tests/lib/random.h
tests_unit_codec_LDADD = $(LIBVSR)
tests_unit_pool_SOURCES = tests/unit/pool.c tests/lib/random.c tests/lib/random.h
tests_unit_pool_LDADD = $(LIBVSR)
tests_unit_slots_SOURCES = tests/unit/slots.c
tests_unit_slots_LDADD = $(LIBVSR)
tests_unit_deadline_SOURCES = tests/unit/deadline.c tests/lib/random.c \
  tests/lib/random.h
tests_unit_deadline_LDADD = $(LIBVSR)
tests_unit_client_SOURCES = tests/unit/client.c tests/lib/random.c tests/lib/random.h
tests_unit_client_LDADD = $(LIBVSR)
tests_unit_uring_translate_SOURCES = tests/unit/uring_translate.c
tests_unit_uring_translate_LDADD = $(LIBVSR)
tests_unit_sim_world_SOURCES = tests/unit/sim_world.c
tests_unit_sim_world_LDADD = $(LIBVSR)
tests_unit_engine_tables_SOURCES = tests/unit/engine_tables.c
tests_unit_engine_tables_LDADD = $(LIBVSR)
tests_unit_link_SOURCES = tests/unit/link.c tests/lib/random.c tests/lib/random.h
tests_unit_link_LDADD = $(LIBVSR)
tests_unit_faulty_executor_SOURCES = tests/unit/faulty_executor.c \
  tests/lib/faulty_executor.c tests/lib/faulty_executor.h tests/lib/random.c \
  tests/lib/random.h
tests_unit_faulty_executor_LDADD = $(LIBVSR)
tests_unit_store_SOURCES = tests/unit/store.c
tests_unit_store_LDADD = $(LIBVSR)
tests_unit_engine_SOURCES = tests/unit/engine.c tests/lib/pure_executor.c \
  tests/lib/pure_executor.h
tests_unit_engine_LDADD = $(LIBVSR)
tests_unit_stream_SOURCES = tests/unit/stream.c tests/lib/random.c tests/lib/random.h
tests_unit_stream_LDADD = $(LIBVSR)
tests_unit_snapshot_SOURCES = tests/unit/snapshot.c tests/lib/random.c tests/lib/random.h
tests_unit_snapshot_LDADD = $(LIBVSR)
tests_unit_linearize_SOURCES = tests/unit/linearize.c tests/lib/linearize.c \
  tests/lib/linearize.h tests/lib/random.c tests/lib/random.h
URING_EXECUTOR = tests/lib/uring_executor.c tests/lib/uring_executor.h
tests_integration_uring_smoke_SOURCES = tests/integration/uring_smoke.c \
  $(URING_EXECUTOR)
tests_integration_uring_smoke_LDADD = $(LIBVSR)
tests_integration_uring_smoke_CFLAGS = $(AM_CFLAGS) -pthread
tests_integration_uring_smoke_LDFLAGS = $(AM_LDFLAGS) -pthread
tests_integration_uring_shared_SOURCES = tests/integration/uring_shared.c
tests_integration_uring_shared_LDADD = $(LIBVSR)
tests_integration_uring_refusals_SOURCES = \
  tests/integration/uring_refusals.c $(URING_EXECUTOR)
tests_integration_uring_refusals_LDADD = $(LIBVSR)
tests_integration_executor_conformance_SOURCES = \
  tests/integration/executor_conformance.c $(URING_EXECUTOR) \
  tests/lib/faulty_executor.c tests/lib/faulty_executor.h \
  tests/lib/random.c tests/lib/random.h
tests_integration_executor_conformance_LDADD = $(LIBVSR)
tests_integration_executor_conformance_CFLAGS = $(AM_CFLAGS) -pthread
tests_integration_executor_conformance_LDFLAGS = $(AM_LDFLAGS) -pthread
# Engines over the simulation or real rings (tests/lib/io_world.h).
IO_WORLD = tests/lib/io_world.c tests/lib/io_world.h $(URING_EXECUTOR) \
  tests/lib/pure_executor.c tests/lib/pure_executor.h \
  tests/lib/faulty_executor.c tests/lib/faulty_executor.h \
  tests/lib/random.c tests/lib/random.h
tests_integration_engine_SOURCES = tests/integration/engine.c $(IO_WORLD)
tests_integration_engine_LDADD = $(LIBVSR)
tests_integration_streams_SOURCES = tests/integration/streams.c $(IO_WORLD)
tests_integration_streams_LDADD = $(LIBVSR)
tests_integration_snapshots_SOURCES = tests/integration/snapshots.c $(IO_WORLD)
tests_integration_snapshots_LDADD = $(LIBVSR)
tests_integration_crash_points_SOURCES = tests/integration/crash_points.c \
  $(IO_WORLD)
tests_integration_crash_points_LDADD = $(LIBVSR)
tests_integration_restart_SOURCES = tests/integration/restart.c $(IO_WORLD)
tests_integration_restart_LDADD = $(LIBVSR)
tests_integration_log_room_SOURCES = tests/integration/log_room.c $(IO_WORLD)
tests_integration_log_room_LDADD = $(LIBVSR)
tests_integration_full_disk_SOURCES = tests/integration/full_disk.c $(IO_WORLD)
tests_integration_full_disk_LDADD = $(LIBVSR)
tests_integration_uring_faults_SOURCES = tests/integration/uring_faults.c \
  $(IO_WORLD)
tests_integration_uring_faults_LDADD = $(LIBVSR)
tests_integration_kernel_refusals_SOURCES = \
  tests/integration/kernel_refusals.c $(IO_WORLD)
tests_integration_kernel_refusals_LDADD = $(LIBVSR)
tests_integration_kv_world_SOURCES = tests/integration/kv_world.c $(IO_WORLD) \
  tests/lib/kv_application.c tests/lib/kv_application.h
tests_integration_kv_world_LDADD = $(LIBVSR)
tests_integration_replication_SOURCES = tests/integration/replication.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_integration_replication_LDADD = $(LIBVSR)
tests_integration_normal_contract_SOURCES = tests/integration/normal_contract.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_integration_normal_contract_LDADD = $(LIBVSR)
tests_integration_reads_SOURCES = tests/integration/reads.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_integration_reads_LDADD = $(LIBVSR)
tests_integration_checkpoints_SOURCES = tests/integration/checkpoints.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_integration_checkpoints_LDADD = $(LIBVSR)
tests_integration_epochs_SOURCES = tests/integration/epochs.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_integration_epochs_LDADD = $(LIBVSR)
tests_integration_lifecycle_SOURCES = tests/integration/lifecycle.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_integration_lifecycle_LDADD = $(LIBVSR)
tests_integration_transitions_SOURCES = tests/integration/transitions.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_integration_transitions_LDADD = $(LIBVSR)
tests_integration_audit_SOURCES = tests/integration/audit.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_integration_audit_LDADD = $(LIBVSR)
tests_integration_transfer_audit_SOURCES = tests/integration/transfer_audit.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_integration_transfer_audit_LDADD = $(LIBVSR)
tests_integration_api_contract_SOURCES = tests/integration/api_contract.c
tests_integration_api_contract_LDADD = $(LIBVSR)
tests_integration_failures_SOURCES = tests/integration/failures.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_integration_failures_LDADD = $(LIBVSR)
tests_integration_view_change_edges_SOURCES = tests/integration/view_change_edges.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_integration_view_change_edges_LDADD = $(LIBVSR)
tests_integration_offers_SOURCES = tests/integration/offers.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_integration_offers_LDADD = $(LIBVSR)
tests_integration_capture_SOURCES = tests/integration/capture.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_integration_capture_LDADD = $(LIBVSR)
tests_integration_clients_SOURCES = tests/integration/clients.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_integration_clients_LDADD = $(LIBVSR)
tests_integration_room_SOURCES = tests/integration/room.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_integration_room_LDADD = $(LIBVSR)
tests_integration_full_log_SOURCES = tests/integration/full_log.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_integration_full_log_LDADD = $(LIBVSR)
tests_regression_trim_resend_SOURCES = tests/regression/trim_resend.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_regression_trim_resend_LDADD = $(LIBVSR)
tests_regression_recovery_coverage_SOURCES = tests/regression/recovery_coverage.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_regression_recovery_coverage_LDADD = $(LIBVSR)
tests_regression_transfer_anchor_SOURCES = tests/regression/transfer_anchor.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_regression_transfer_anchor_LDADD = $(LIBVSR)
tests_regression_transfer_skips_committed_SOURCES = \
  tests/regression/transfer_skips_committed.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_regression_transfer_skips_committed_LDADD = $(LIBVSR)
tests_regression_witness_prefix_SOURCES = tests/regression/witness_prefix.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_regression_witness_prefix_LDADD = $(LIBVSR)
tests_regression_witness_stale_anchor_SOURCES = \
  tests/regression/witness_stale_anchor.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_regression_witness_stale_anchor_LDADD = $(LIBVSR)
tests_regression_pressure_reload_SOURCES = tests/regression/pressure_reload.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_regression_pressure_reload_LDADD = $(LIBVSR)
tests_regression_lagging_reload_SOURCES = tests/regression/lagging_reload.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_regression_lagging_reload_LDADD = $(LIBVSR)
tests_regression_matching_retry_after_eviction_SOURCES = \
  tests/regression/matching_retry_after_eviction.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_regression_matching_retry_after_eviction_LDADD = $(LIBVSR)
tests_regression_covered_request_route_SOURCES = \
  tests/regression/covered_request_route.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_regression_covered_request_route_LDADD = $(LIBVSR)
tests_regression_limit_from_deposed_primary_SOURCES = \
  tests/regression/limit_from_deposed_primary.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_regression_limit_from_deposed_primary_LDADD = $(LIBVSR)
tests_regression_load_across_epochs_SOURCES = \
  tests/regression/load_across_epochs.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_regression_load_across_epochs_LDADD = $(LIBVSR)
tests_regression_check_epoch_in_handoff_SOURCES = \
  tests/regression/check_epoch_in_handoff.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_regression_check_epoch_in_handoff_LDADD = $(LIBVSR)
tests_regression_anchor_behind_applied_SOURCES = \
  tests/regression/anchor_behind_applied.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_regression_anchor_behind_applied_LDADD = $(LIBVSR)
tests_regression_reply_restore_SOURCES = tests/regression/reply_restore.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_regression_reply_restore_LDADD = $(LIBVSR)
tests_regression_restore_client_load_SOURCES = \
  tests/regression/restore_client_load.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_regression_restore_client_load_LDADD = $(LIBVSR)
tests_regression_view_change_minimum_SOURCES = \
  tests/regression/view_change_minimum.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_regression_view_change_minimum_LDADD = $(LIBVSR)
tests_regression_late_vote_SOURCES = tests/regression/late_vote.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_regression_late_vote_LDADD = $(LIBVSR)
tests_regression_called_view_SOURCES = tests/regression/called_view.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_regression_called_view_LDADD = $(LIBVSR)
tests_regression_recovery_below_view_SOURCES = \
  tests/regression/recovery_below_view.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_regression_recovery_below_view_LDADD = $(LIBVSR)
tests_regression_called_catchup_SOURCES = tests/regression/called_catchup.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_regression_called_catchup_LDADD = $(LIBVSR)
tests_regression_commit_before_start_view_SOURCES = \
  tests/regression/commit_before_start_view.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_regression_commit_before_start_view_LDADD = $(LIBVSR)
tests_regression_stuck_disk_SOURCES = tests/regression/stuck_disk.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_regression_stuck_disk_LDADD = $(LIBVSR)
tests_regression_recovery_before_boundary_SOURCES = \
  tests/regression/recovery_before_boundary.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_regression_recovery_before_boundary_LDADD = $(LIBVSR)
tests_regression_restart_without_refill_SOURCES = \
  tests/regression/restart_without_refill.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_regression_restart_without_refill_LDADD = $(LIBVSR)
tests_regression_admitted_recovery_SOURCES = \
  tests/regression/admitted_recovery.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_regression_admitted_recovery_LDADD = $(LIBVSR)
tests_regression_seeded_recovery_SOURCES = \
  tests/regression/seeded_recovery.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_regression_seeded_recovery_LDADD = $(LIBVSR)
tests_regression_demoted_before_installed_SOURCES = \
  tests/regression/demoted_before_installed.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_regression_demoted_before_installed_LDADD = $(LIBVSR)
tests_regression_witness_recovery_SOURCES = \
  tests/regression/witness_recovery.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_regression_witness_recovery_LDADD = $(LIBVSR)
tests_regression_review_epoch_recovery_vote_SOURCES = \
  tests/regression/review_epoch_recovery_vote.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_regression_review_epoch_recovery_vote_LDADD = $(LIBVSR)
tests_regression_epoch_announcement_recovery_SOURCES = \
  tests/regression/epoch_announcement_recovery.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_regression_epoch_announcement_recovery_LDADD = $(LIBVSR)
tests_regression_next_epoch_before_steady_SOURCES = \
  tests/regression/next_epoch_before_steady.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_regression_next_epoch_before_steady_LDADD = $(LIBVSR)
tests_regression_stranded_handoff_SOURCES = \
  tests/regression/stranded_handoff.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_regression_stranded_handoff_LDADD = $(LIBVSR)
tests_regression_skipped_removal_SOURCES = \
  tests/regression/skipped_removal.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_regression_skipped_removal_LDADD = $(LIBVSR)
tests_regression_restart_seed_SOURCES = \
  tests/regression/restart_seed.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_regression_restart_seed_LDADD = $(LIBVSR)
tests_regression_fence_before_normal_SOURCES = \
  tests/regression/fence_before_normal.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_regression_fence_before_normal_LDADD = $(LIBVSR)
tests_regression_hard_state_continues_SOURCES = \
  tests/regression/hard_state_continues.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_regression_hard_state_continues_LDADD = $(LIBVSR)
tests_regression_boundary_from_view_change_SOURCES = \
  tests/regression/boundary_from_view_change.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_regression_boundary_from_view_change_LDADD = $(LIBVSR)
tests_regression_learner_restart_SOURCES = tests/regression/learner_restart.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_regression_learner_restart_LDADD = $(LIBVSR)
tests_regression_learner_follows_SOURCES = tests/regression/learner_follows.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_regression_learner_follows_LDADD = $(LIBVSR)
tests_regression_recovery_into_handoff_SOURCES = \
  tests/regression/recovery_into_handoff.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_regression_recovery_into_handoff_LDADD = $(LIBVSR)
tests_regression_dead_backup_apply_SOURCES = \
  tests/regression/dead_backup_apply.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_regression_dead_backup_apply_LDADD = $(LIBVSR)
tests_regression_held_store_deadline_SOURCES = \
  tests/regression/held_store_deadline.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_regression_held_store_deadline_LDADD = $(LIBVSR)
tests_regression_stuck_backup_messages_SOURCES = \
  tests/regression/stuck_backup_messages.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_regression_stuck_backup_messages_LDADD = $(LIBVSR)
tests_regression_waiting_status_SOURCES = \
  tests/regression/waiting_status.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_regression_waiting_status_LDADD = $(LIBVSR)
tests_regression_handoff_refuses_discovery_SOURCES = \
  tests/regression/handoff_refuses_discovery.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_regression_handoff_refuses_discovery_LDADD = $(LIBVSR)
tests_regression_donor_changes_view_SOURCES = \
  tests/regression/donor_changes_view.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_regression_donor_changes_view_LDADD = $(LIBVSR)
tests_regression_promoted_witness_SOURCES = \
  tests/regression/promoted_witness.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_regression_promoted_witness_LDADD = $(LIBVSR)
tests_regression_primary_store_bytes_SOURCES = \
  tests/regression/primary_store_bytes.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_regression_primary_store_bytes_LDADD = $(LIBVSR)
tests_regression_compare_load_order_SOURCES = \
  tests/regression/compare_load_order.c $(IO_WORLD)
tests_regression_compare_load_order_LDADD = $(LIBVSR)
tests_regression_completion_priority_SOURCES = \
  tests/regression/completion_priority.c $(IO_WORLD)
tests_regression_completion_priority_LDADD = $(LIBVSR)
tests_regression_kv_small_replies_SOURCES = \
  tests/regression/kv_small_replies.c $(IO_WORLD) \
  tests/lib/kv_application.c tests/lib/kv_application.h
tests_regression_kv_small_replies_LDADD = $(LIBVSR)
tests_regression_partition_heal_SOURCES = \
  tests/regression/partition_heal.c $(IO_WORLD)
tests_regression_partition_heal_LDADD = $(LIBVSR)
tests_regression_api_init_out_SOURCES = tests/regression/api_init_out.c
tests_regression_api_init_out_LDADD = $(LIBVSR)
CLUSTER_SCENARIO = tests/fuzzy/scenario.c tests/fuzzy/scenario.h \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_fuzzy_cluster_SOURCES = tests/fuzzy/cluster.c $(CLUSTER_SCENARIO) \
  tests/lib/random.c tests/lib/random.h
tests_fuzzy_cluster_LDADD = $(LIBVSR)
# The same scheduler with a wider default flag union: 16 seeds of
# 1+4+8+16+64. Flags 2 and 32 join them only in the campaigns listed in
# docs/design/testing.md, to bound the time of a check.
tests_fuzzy_cluster_extended_SOURCES = $(tests_fuzzy_cluster_SOURCES)
tests_fuzzy_cluster_extended_CPPFLAGS = $(AM_CPPFLAGS) \
  -DCLUSTER_DEFAULT_COUNT=16 -DCLUSTER_DEFAULT_PROFILE=93
tests_fuzzy_cluster_extended_LDADD = $(LIBVSR)
# 16 seeds of 128. In both durability modes some of them fail if a primary
# counts a vote from before its sender's crash.
tests_fuzzy_cluster_late_votes_SOURCES = $(tests_fuzzy_cluster_SOURCES)
tests_fuzzy_cluster_late_votes_CPPFLAGS = $(AM_CPPFLAGS) \
  -DCLUSTER_DEFAULT_COUNT=16 -DCLUSTER_DEFAULT_PROFILE=128
tests_fuzzy_cluster_late_votes_LDADD = $(LIBVSR)
# Two seeds of 32+128 in a row. Seed 3 fails if a member that lost its disk may
# forget that it owes a recovery.
tests_fuzzy_cluster_late_membership_SOURCES = $(tests_fuzzy_cluster_SOURCES)
tests_fuzzy_cluster_late_membership_CPPFLAGS = $(AM_CPPFLAGS) \
  -DCLUSTER_DEFAULT_SEED=3 -DCLUSTER_DEFAULT_COUNT=2 \
  -DCLUSTER_DEFAULT_PROFILE=160
tests_fuzzy_cluster_late_membership_LDADD = $(LIBVSR)
# 16 seeds of 1+4+8+16+64+256+512: the wider union, short of room.
tests_fuzzy_cluster_room_SOURCES = $(tests_fuzzy_cluster_SOURCES)
tests_fuzzy_cluster_room_CPPFLAGS = $(AM_CPPFLAGS) \
  -DCLUSTER_DEFAULT_COUNT=16 -DCLUSTER_DEFAULT_PROFILE=861
tests_fuzzy_cluster_room_LDADD = $(LIBVSR)
# The seeded I/O scheduler (docs/design/iocluster.md): one file per family of
# faults behind iocluster.h, and one of client programs that run
# tests/lib/kv_application and check it with tests/lib/linearize. Without
# arguments, seeds 3, 11 and 12 of profiles 2 and 260 (4 and 256), of 1983
# (every flag) and of 36 (4 and 32), 200 actions each.
tests_fuzzy_iocluster_SOURCES = tests/fuzzy/iocluster.c \
  tests/fuzzy/iocluster.h tests/fuzzy/iocluster_network.c \
  tests/fuzzy/iocluster_harsh.c tests/fuzzy/iocluster_disks.c \
  tests/fuzzy/iocluster_damage.c tests/fuzzy/iocluster_kernel.c \
  tests/fuzzy/iocluster_members.c \
  tests/fuzzy/iocluster_clients.c \
  tests/lib/kv_application.c tests/lib/kv_application.h \
  tests/lib/linearize.c tests/lib/linearize.h $(IO_WORLD)
tests_fuzzy_iocluster_LDADD = $(LIBVSR)
# Narrated programs over the in-memory host, each also a test
# (tests/walkthroughs/README.md).
WALKTHROUGH_HOST = tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h \
  tests/lib/kv_application.c tests/lib/kv_application.h \
  tests/walkthroughs/common.c tests/walkthroughs/common.h
tests_walkthroughs_replication_SOURCES = tests/walkthroughs/replication.c \
  $(WALKTHROUGH_HOST)
tests_walkthroughs_replication_LDADD = $(LIBVSR)
tests_walkthroughs_failover_SOURCES = tests/walkthroughs/failover.c \
  $(WALKTHROUGH_HOST)
tests_walkthroughs_failover_LDADD = $(LIBVSR)
tests_walkthroughs_checkpoint_SOURCES = tests/walkthroughs/checkpoint.c \
  $(WALKTHROUGH_HOST)
tests_walkthroughs_checkpoint_LDADD = $(LIBVSR)
tests_walkthroughs_epochs_SOURCES = tests/walkthroughs/epochs.c \
  $(WALKTHROUGH_HOST)
tests_walkthroughs_epochs_LDADD = $(LIBVSR)
tests_walkthroughs_reads_SOURCES = tests/walkthroughs/reads.c \
  $(WALKTHROUGH_HOST)
tests_walkthroughs_reads_LDADD = $(LIBVSR)
tests_walkthroughs_witness_SOURCES = tests/walkthroughs/witness.c \
  $(WALKTHROUGH_HOST)
tests_walkthroughs_witness_LDADD = $(LIBVSR)
EXTRA_PROGRAMS = tests/benchmark/core examples/kv tests/integration/kv_ring \
  tests/unit/kv_connections tests/integration/kv_server
tests_benchmark_core_SOURCES = tests/benchmark/core.c \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_benchmark_core_LDADD = $(LIBVSR)
tests_benchmark_core_LDFLAGS = $(AM_LDFLAGS) -Wl,--wrap=vsr_step
# A real-world example (examples/README.md), which only `make examples/kv`
# builds (decisions/examples-outside-make-check). It sees the public headers
# alone, so that an include of src/ or tests/ doesn't compile.
KV_RING = examples/kv-ring.c examples/kv-ring.h
KV_SERVER = examples/kv-server.c examples/kv.h examples/kv-app.c \
  examples/kv-app.h examples/kv-connections.c examples/kv-connections.h \
  examples/kv-wire.c examples/kv-wire.h examples/kv-progress.h
examples_kv_SOURCES = examples/kv.c examples/kv-client.c $(KV_SERVER) $(KV_RING)
examples_kv_CPPFLAGS = -I$(top_srcdir)/include
if JEPSEN_PROGRESS_TRACE
# Temporary comparison mode only: the example supplies the private trace buffer.
examples_kv_CPPFLAGS += -I$(top_srcdir)/src
endif
examples_kv_LDADD = $(LIBVSR)
# The Jepsen report fixtures use the same writer as the comparison build.
EXTRA_PROGRAMS += tests/jepsen/progress-fixture
tests_jepsen_progress_fixture_SOURCES = tests/jepsen/progress-fixture.c
tests_jepsen_progress_fixture_CPPFLAGS = $(AM_CPPFLAGS) -I$(top_srcdir)/examples
tests_jepsen_progress_fixture_LDADD =
if JEPSEN_PROGRESS_TRACE
tests_jepsen_progress_fixture_SOURCES += \
  tests/lib/memory.c tests/lib/memory.h \
  tests/lib/memory_cluster.c tests/lib/memory_cluster.h
tests_jepsen_progress_fixture_LDADD += $(LIBVSR)
endif
# Opt-in test of the example driver against scripted Linux queue and syscall
# results. Neither this test nor the example is built by `make check`.
tests_integration_kv_ring_SOURCES = tests/integration/kv_ring.c $(KV_RING)
tests_integration_kv_ring_CPPFLAGS = $(examples_kv_CPPFLAGS) \
  -I$(top_srcdir)/examples -I$(top_srcdir)/tests
tests_integration_kv_ring_LDFLAGS = $(AM_LDFLAGS) -Wl,--wrap=syscall \
  -Wl,--wrap=mmap -Wl,--wrap=munmap -Wl,--wrap=close -Wl,--wrap=clock_gettime \
  -Wl,--wrap=vsr_io_ring_prep
tests_integration_kv_ring_LDADD = $(LIBVSR)
# The example's ring-free connection check is opt-in as well.
tests_unit_kv_connections_SOURCES = tests/unit/kv_connections.c \
  examples/kv-connections.c examples/kv-connections.h examples/kv-wire.c \
  examples/kv-wire.h examples/kv.h
tests_unit_kv_connections_CPPFLAGS = $(AM_CPPFLAGS) -I$(top_srcdir)/examples
tests_unit_kv_connections_LDADD =
# Run the actual server loop against a scripted ring and engine events.
tests_integration_kv_server_SOURCES = tests/integration/kv_server.c \
  $(KV_SERVER) examples/kv-ring.h
tests_integration_kv_server_CPPFLAGS = $(examples_kv_CPPFLAGS) \
  -I$(top_srcdir)/examples -I$(top_srcdir)/tests
tests_integration_kv_server_LDFLAGS = $(AM_LDFLAGS) -Wl,--wrap=signalfd \
  -Wl,--wrap=getrandom \
  -Wl,--wrap=socket -Wl,--wrap=vsr_io_attach -Wl,--wrap=vsr_io_detach \
  -Wl,--wrap=vsr_io_replica_core -Wl,--wrap=vsr_io_replica_status \
  -Wl,--wrap=vsr_deinit -Wl,--wrap=vsr_io_poll -Wl,--wrap=vsr_io_complete \
  -Wl,--wrap=vsr_io_submit -Wl,--wrap=vsr_io_prepare
tests_integration_kv_server_LDADD = $(LIBVSR)
CLEANFILES = examples/kv tests/integration/kv_ring tests/unit/kv_connections \
  tests/integration/kv_server
TESTS = $(check_PROGRAMS)

# Keep the public signatures and descriptor layouts checked independently.
check_LIBRARIES = tests/integration/libheader.a
tests_integration_libheader_a_SOURCES = tests/integration/header.c \
  tests/integration/header_ring_system.c tests/integration/header_ring_liburing.c

if FUZZING
noinst_PROGRAMS = tests/fuzzy/checked tests/fuzzy/validation tests/fuzzy/cluster_fuzz \
  tests/fuzzy/frame tests/fuzzy/entry tests/fuzzy/recovery
tests_fuzzy_checked_SOURCES = tests/fuzzy/checked.c
tests_fuzzy_checked_LDADD = $(LIBVSR)
tests_fuzzy_checked_LDFLAGS = $(AM_LDFLAGS) -fsanitize=fuzzer
tests_fuzzy_validation_SOURCES = tests/fuzzy/validation.c
tests_fuzzy_validation_LDADD = $(LIBVSR)
tests_fuzzy_validation_LDFLAGS = $(AM_LDFLAGS) -fsanitize=fuzzer
tests_fuzzy_cluster_fuzz_SOURCES = tests/fuzzy/cluster_fuzz.c $(CLUSTER_SCENARIO)
tests_fuzzy_cluster_fuzz_LDADD = $(LIBVSR)
tests_fuzzy_cluster_fuzz_LDFLAGS = $(AM_LDFLAGS) -fsanitize=fuzzer
tests_fuzzy_frame_SOURCES = tests/fuzzy/frame.c
tests_fuzzy_frame_LDADD = $(LIBVSR)
tests_fuzzy_frame_LDFLAGS = $(AM_LDFLAGS) -fsanitize=fuzzer
tests_fuzzy_entry_SOURCES = tests/fuzzy/entry.c
tests_fuzzy_entry_LDADD = $(LIBVSR)
tests_fuzzy_entry_LDFLAGS = $(AM_LDFLAGS) -fsanitize=fuzzer
# The recovery harness includes the store unit test for its harness.
tests_fuzzy_recovery_SOURCES = tests/fuzzy/recovery.c
tests_fuzzy_recovery_LDADD = $(LIBVSR)
tests_fuzzy_recovery_LDFLAGS = $(AM_LDFLAGS) -fsanitize=fuzzer
endif

EXTRA_DIST = \
  bootstrap vsr.pc.in .clang-format .clang-tidy .editorconfig .gitignore \
  .github/workflows/ci.yml .github/workflows/jepsen.yml \
  .github/workflows/jepsen-faults.yml .github/workflows/jepsen-job.yml \
  README.md docs/protocol.md docs/vsr-api.md docs/development.md \
  src/io/uapi/README.md tests/README.md tests/regression/README.md \
  tests/benchmark/README.md tests/jepsen/README.md tests/jepsen/cluster \
  tests/jepsen/tcp-resume.py \
  tests/jepsen/run-ci tests/jepsen/run-ci-test tests/jepsen/ci-report.clj \
  tests/jepsen/ci-progress.clj tests/jepsen/src/vsr/kv/progress_clock.clj \
  tests/jepsen/project.clj tests/jepsen/src/vsr/kv.clj \
  tests/jepsen/src/vsr/kv/checker.clj tests/jepsen/src/vsr/kv/client.clj \
  tests/jepsen/src/vsr/kv/db.clj tests/jepsen/src/vsr/kv/nodes.clj \
  tests/jepsen/test/vsr/kv/checker_test.clj \
  tests/jepsen/test/vsr/kv/client_test.clj \
  tests/jepsen/test/vsr/kv/db_test.clj tests/jepsen/test/vsr/kv/nodes_test.clj \
  tests/walkthroughs/README.md \
  examples/README.md examples/kv-loopback \
  AGENTS.md CLAUDE.md CODING.md DESIGN.md tools/docs docs/design

EXTRA_DIST += docs/papers.md

# Ask Clang for matching tools, including Debian's versioned installations.
# Override with e.g. make format-check CLANG_FORMAT=clang-format-18.
CLANG_FORMAT = $(shell $(CC) -print-prog-name=clang-format)
CLANG_TIDY = $(shell $(CC) -print-prog-name=clang-tidy)
SCAN_BUILD = $(shell $(CC) -print-prog-name=scan-build)
LLVM_COV = $(shell $(CC) -print-prog-name=llvm-cov)
LLVM_PROFDATA = $(shell $(CC) -print-prog-name=llvm-profdata)
# The vendored kernel headers under src/io/uapi keep the kernel's style.
FORMAT_FILES = find $(srcdir)/include $(srcdir)/src $(srcdir)/tests $(srcdir)/examples \
  -path '*/src/io/uapi' -prune -o -type f \( -name '*.c' -o -name '*.h' \) -print0
# Overridable from the environment as well as the command line.
FUZZ_RUNS ?= 10000
FUZZ_ARGS ?=

.PHONY: check-build check-unit check-integration check-regression check-fuzzy \
  check-walkthroughs check-docs format format-check lint \
  compile-commands tidy cppcheck analyze shellcheck check-valgrind coverage fuzz

.PHONY: benchmark
benchmark: tests/benchmark/core
	./tests/benchmark/core

# All of them are prerequisites of one rule, so that make -k reports the errors
# of every file in one run.
check-build: config.h $(lib_LIBRARIES) $(noinst_PROGRAMS) $(check_PROGRAMS) \
  $(check_LIBRARIES)

check-unit: check-build
	$(MAKE) check TESTS='$(UNIT_TESTS)'

check-integration: check-build
	$(MAKE) check TESTS='$(INTEGRATION_TESTS)'

check-regression: check-build
	$(MAKE) check TESTS='$(REGRESSION_TESTS)'

check-fuzzy: check-build
	$(MAKE) check TESTS='$(FUZZY_TESTS)'

check-walkthroughs: check-build
	$(MAKE) check TESTS='$(WALKTHROUGH_TESTS)'

# The design tree's sizes, links, coverage and records; see tools/docs.
check-docs:
	cd $(srcdir) && ./tools/docs check

format:
	$(FORMAT_FILES) | xargs -0 $(CLANG_FORMAT) -i

format-check:
	$(FORMAT_FILES) | xargs -0 $(CLANG_FORMAT) --dry-run --Werror

shellcheck:
	shellcheck $(srcdir)/bootstrap $(srcdir)/tools/docs \
	  $(srcdir)/tests/jepsen/cluster $(srcdir)/examples/kv-loopback

# Clean first: an incremental/no-op Bear build produces an incomplete database.
compile-commands:
	$(MAKE) clean
	bear --output compile_commands.json -- $(MAKE) check-build

compile_commands.json:
	@echo 'Run make compile-commands first.' >&2; exit 1

# Each source once, though many programs list the test libraries. Every file is
# checked; the failing ones are named at the end.
TIDY_FILES = $(sort $(filter %.c,$(SOURCES)))

tidy: compile_commands.json
	@failed=; for file in $(TIDY_FILES); do \
	  $(CLANG_TIDY) --quiet -p . $(srcdir)/$$file || failed="$$failed $$file"; \
	done; \
	if test -n "$$failed"; then \
	  echo "clang-tidy failed:$$failed" >&2; exit 1; \
	fi

# The const* suggestions are style-only and keep signatures symmetric with
# callbacks and mutating siblings. Tests mutate objects that stores, graphs
# and memberships hold by pointer, which the flow analysis reads as unused
# or redundant stores. The other checks stay fatal.
cppcheck: compile_commands.json
	cppcheck --project=compile_commands.json --enable=warning,style,performance,portability \
	  --error-exitcode=1 --inline-suppr --suppress=missingIncludeSystem \
	  --suppress=constParameterPointer --suppress=constVariablePointer \
	  --suppress=constParameterCallback --suppress=constVariable \
	  --suppress='unreadVariable:*/tests/*' --suppress='redundantAssignment:*/tests/*'

lint: format-check shellcheck tidy cppcheck

analyze:
	$(MAKE) clean
	$(SCAN_BUILD) --status-bugs --use-cc='$(CC)' -o analysis $(MAKE) check-build

check-valgrind:
	@test '$(VSR_SANITIZE)' = no || { echo 'Use an unsanitized build for Valgrind.' >&2; exit 1; }
	$(MAKE) check LOG_COMPILER='valgrind --error-exitcode=1 --leak-check=full --show-leak-kinds=all --errors-for-leak-kinds=all --track-origins=yes'

if COVERAGE
COVERAGE_ARGS = $(addprefix -object=,$(check_PROGRAMS)) -instr-profile=coverage/vsr.profdata -ignore-filename-regex='(/tests/|/usr/)'
coverage:
	rm -rf coverage
	$(MKDIR_P) coverage
	LLVM_PROFILE_FILE='$(abs_builddir)/coverage/%m-%p.profraw' $(MAKE) check
	$(LLVM_PROFDATA) merge -sparse coverage/*.profraw -o coverage/vsr.profdata
	$(LLVM_COV) report $(COVERAGE_ARGS)
	$(LLVM_COV) show $(COVERAGE_ARGS) -format=html -output-dir=coverage/html -show-branches=count
	$(LLVM_COV) export $(COVERAGE_ARGS) -format=lcov > coverage/coverage.lcov
else
coverage:
	@echo 'Configure a separate build with --enable-coverage first.' >&2; exit 1
endif

if FUZZING
# The codec unit test seeds the frame corpus with valid encodings of every
# frame, record, superblock, segment header and clients file it builds, and
# the entry corpus with APPEND payloads of every entry type; the store unit
# test seeds the recovery corpus with its default walks.
fuzz: tests/fuzzy/checked tests/fuzzy/validation tests/fuzzy/cluster_fuzz \
  tests/fuzzy/frame tests/fuzzy/entry tests/fuzzy/recovery tests/unit/codec \
  tests/unit/store
	$(MKDIR_P) tests/fuzzy/corpus/checked tests/fuzzy/corpus/validation \
	  tests/fuzzy/corpus/cluster tests/fuzzy/corpus/frame \
	  tests/fuzzy/corpus/entry tests/fuzzy/corpus/recovery tests/fuzzy/artifacts
	VSR_CODEC_CORPUS=tests/fuzzy/corpus/frame \
	  VSR_CODEC_ENTRY_CORPUS=tests/fuzzy/corpus/entry ./tests/unit/codec
	VSR_RECOVERY_CORPUS=tests/fuzzy/corpus/recovery ./tests/unit/store
	./tests/fuzzy/checked -runs=$(FUZZ_RUNS) -max_len=64 \
	  -artifact_prefix=tests/fuzzy/artifacts/ $(FUZZ_ARGS) tests/fuzzy/corpus/checked
	./tests/fuzzy/validation -runs=$(FUZZ_RUNS) -max_len=256 \
	  -artifact_prefix=tests/fuzzy/artifacts/ $(FUZZ_ARGS) tests/fuzzy/corpus/validation
	./tests/fuzzy/cluster_fuzz -runs=$(FUZZ_RUNS) -max_len=512 \
	  -artifact_prefix=tests/fuzzy/artifacts/ $(FUZZ_ARGS) tests/fuzzy/corpus/cluster
	./tests/fuzzy/frame -runs=$(FUZZ_RUNS) -max_len=4096 \
	  -artifact_prefix=tests/fuzzy/artifacts/ $(FUZZ_ARGS) tests/fuzzy/corpus/frame
	./tests/fuzzy/entry -runs=$(FUZZ_RUNS) -max_len=4096 \
	  -artifact_prefix=tests/fuzzy/artifacts/ $(FUZZ_ARGS) tests/fuzzy/corpus/entry
	./tests/fuzzy/recovery -runs=$(FUZZ_RUNS) -max_len=4096 \
	  -artifact_prefix=tests/fuzzy/artifacts/ $(FUZZ_ARGS) tests/fuzzy/corpus/recovery
else
fuzz:
	@echo 'Configure a separate build with --enable-fuzzing first.' >&2; exit 1
endif

clean-local:
	-rm -rf coverage analysis

distclean-local:
	-rm -f compile_commands.json

# Fuzz corpora/crashes are deliberately retained by clean and distclean.
