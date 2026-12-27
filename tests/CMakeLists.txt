#
# qb - C++ Actor Framework
# Copyright (c) 2011-2026 qb - isndev (cpp.actor). All rights reserved.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#         http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
#         limitations under the License.
#
# -----------------------------------------------------------------------------
# qbm-redis tiered test suite (unit / system / integration / benchmark).
#   unit/        pure RESP/reply/type logic, daemon-free, parallel-safe (no lock)
#   system/      in-process loopback socket, no external daemon (reconnect UAF)
#   integration/ needs live redis:6379 — REQUIRES live (skip-not-fail), shares the
#                qb_redis_integration RESOURCE_LOCK (serialized FLUSHALL against one DB)
#   benchmark/   google-benchmark; RESP codec + client loopback (daemon-free)
# Includes resolve "../redis.h" / "../../shared/*.h" via INCLUDES=tests dir.
# -----------------------------------------------------------------------------

function(qredis_test TIER NAME RELPATH)
    cmake_parse_arguments(T "" "" "REQUIRES;EXTRA_LABELS" ${ARGN})
    qb_register_module_test(
            MODULE_NAME redis TIER ${TIER} TEST_NAME ${NAME}
            SOURCES ${RELPATH}
            INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}
            LABELS module:qbm-redis tier:${TIER} ${T_EXTRA_LABELS}
            REQUIRES ${T_REQUIRES})
endfunction()

function(qredis_itest NAME RELPATH)
    cmake_parse_arguments(T "" "" "REQUIRES;EXTRA_LABELS" ${ARGN})
    qb_register_module_test(
            MODULE_NAME redis TIER integration TEST_NAME ${NAME}
            SOURCES ${RELPATH}
            INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}
            LABELS module:qbm-redis tier:integration coroutine ${T_EXTRA_LABELS}
            REQUIRES live ${T_REQUIRES}
            RESOURCE_LOCK qb_redis_integration)
endfunction()

function(qredis_bench NAME RELPATH)
    qb_register_module_benchmark(
            MODULE_NAME redis BENCH_NAME ${NAME}
            SOURCES ${RELPATH}
            INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}
            LABELS module:qbm-redis bench parser)
endfunction()

# UNIT — pure logic, parallel-safe, no lock
qredis_test(unit resp-codec unit/parser/resp-codec.cpp EXTRA_LABELS parser)
qredis_test(unit resp-aggregate-reserve unit/parser/resp-aggregate-reserve.cpp EXTRA_LABELS parser)
qredis_test(unit resp-buffer unit/parser/resp-buffer.cpp EXTRA_LABELS parser)
qredis_test(unit resp-types unit/parser/resp-types.cpp EXTRA_LABELS parser)
qredis_test(unit platform-macros unit/parser/platform-macros.cpp EXTRA_LABELS parser)
qredis_test(unit program-names unit/parser/program-names.cpp EXTRA_LABELS parser)
qredis_test(unit reply-parse unit/reply/reply-parse.cpp EXTRA_LABELS reply)
# It replaces the global allocation functions (each allocation of a reading is refused in turn): not under clang's Thread-,
# Memory- or DataFlowSanitizer off Apple, nor its LeakSanitizer alone, whose runtimes -- static archives -- define every
# form strong, each replaced one a duplicate definition at the link (Huly QB-1284; the gate of qb and of the two others).
if (NOT (CMAKE_CXX_COMPILER_ID MATCHES "Clang" AND NOT APPLE
         AND (QB_SANITIZE MATCHES "thread|memory|dataflow" OR (QB_SANITIZE MATCHES "leak" AND NOT QB_SANITIZE MATCHES "address"))))
    qredis_test(unit reply-alloc-failure unit/reply/reply-alloc-failure.cpp EXTRA_LABELS reply)
endif ()
qredis_test(unit redirection unit/reply/redirection.cpp EXTRA_LABELS reply)
qredis_test(unit reply-serialize unit/reply/reply-serialize.cpp EXTRA_LABELS reply)
qredis_test(unit reply-wrapper unit/reply/reply-wrapper.cpp EXTRA_LABELS reply)
qredis_test(unit reply-extractors unit/reply/reply-extractors.cpp EXTRA_LABELS reply)
qredis_test(unit reply-json-decode unit/reply/reply-json-decode.cpp EXTRA_LABELS reply)
qredis_test(unit interval-formatting unit/types/interval-formatting.cpp EXTRA_LABELS types)
qredis_test(unit value-domain-types unit/types/value-domain-types.cpp EXTRA_LABELS types)
qredis_test(unit transaction-args-validation unit/commands/transaction-args-validation.cpp EXTRA_LABELS commands)
qredis_test(unit empty-arg-guards unit/commands/empty-arg-guards.cpp EXTRA_LABELS commands)

# SYSTEM — loopback, no daemon
qredis_test(system reconnect-lifetime-uaf system/connection/reconnect-lifetime-uaf.cpp EXTRA_LABELS coroutine)
qredis_test(system consumer-unknown-push system/connection/consumer-unknown-push.cpp EXTRA_LABELS pubsub)
qredis_test(system ssl-context system/connection/redis-ssl-context.cpp REQUIRES ssl EXTRA_LABELS ssl)
qredis_test(system reconnect-carries-nothing system/connection/reconnect-carries-nothing.cpp)
qredis_test(system co-consumer-lifecycle system/connection/co-consumer-lifecycle.cpp EXTRA_LABELS pubsub coroutine)
qredis_test(system reconnect-disconnected-callback system/connection/reconnect-disconnected-callback.cpp EXTRA_LABELS coroutine)
qredis_test(system monitor-stream system/connection/monitor-stream.cpp)
# Huly QB-1246: a client with static storage -- destroyed after the main thread's event loop -- ends cleanly at process
# exit, one child process per client and per state, against a scripted peer. The relay and the judge's tools are qb's
# (static_exit_support.h). Every case is a death test, 59 of them (28 TEST_P at two exit sites, 3 TEST_F), each a child
# process: about 1 s on Linux, where a child is a fork, and 22-23 s on Windows, where it is the binary started again --
# the daemon has no part in it (the integration copy below takes the same time).
qredis_test(system client-static-exit system/connection/client-static-exit.cpp EXTRA_LABELS coroutine)
if (TARGET qbm-redis-test-system-client-static-exit)
    target_include_directories(qbm-redis-test-system-client-static-exit PRIVATE "${QB_ROOT_DIR}/tests/io/shared")
endif ()
# The same cases with the relay in front of the live redis-server (REDIS_URI) instead of the scripted peer.
qb_register_module_test(
        MODULE_NAME redis TIER integration TEST_NAME client-static-exit
        SOURCES system/connection/client-static-exit.cpp
        INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}
        DEFINES QB_STATIC_EXIT_DAEMON=1
        LABELS module:qbm-redis tier:integration coroutine
        REQUIRES live
        RESOURCE_LOCK qb_redis_integration)
if (TARGET qbm-redis-test-integration-client-static-exit)
    target_include_directories(qbm-redis-test-integration-client-static-exit PRIVATE "${QB_ROOT_DIR}/tests/io/shared")
endif ()

# AF_UNIX is a POSIX transport contract. REDIS_UNIX_SOCKET names a private live daemon;
# an absent variable skips locally, but both Linux CI suites provide and verify it.
qb_register_module_test(
        MODULE_NAME redis TIER system TEST_NAME unix-socket-connection
        SOURCES system/connection/unix-socket-connection.cpp
        LABELS module:qbm-redis tier:system unix-socket coroutine
        REQUIRES live
        RESOURCE_LOCK qb_redis_integration
        WINDOWS_EXCLUDE)

# INTEGRATION — live redis:6379 (REQUIRES live, RESOURCE_LOCK)
qredis_itest(connection-commands integration/connection/connection-commands.cpp)
qredis_itest(pipeline integration/connection/pipeline.cpp)
qredis_itest(reconnect-resilience integration/connection/reconnect-resilience.cpp EXTRA_LABELS slow)
qredis_itest(string-commands integration/string/string-commands.cpp)
qredis_itest(key-commands integration/key/key-commands.cpp)
qredis_itest(bitmap-commands integration/bitmap/bitmap-commands.cpp)
qredis_itest(list-commands integration/list/list-commands.cpp)
qredis_itest(hash-commands integration/hash/hash-commands.cpp)
qredis_itest(set-commands integration/set/set-commands.cpp)
qredis_itest(sorted-set-commands integration/sorted-set/sorted-set-commands.cpp)
qredis_itest(hyperloglog-commands integration/hyperloglog/hyperloglog-commands.cpp)
qredis_itest(geo-commands integration/geo/geo-commands.cpp)
qredis_itest(stream-commands integration/stream/stream-commands.cpp)
qredis_itest(transaction-multi-exec integration/transaction/transaction-multi-exec.cpp)
qredis_itest(scripting-commands integration/scripting/scripting-commands.cpp)
qredis_itest(eval-json integration/scripting/eval-json.cpp)
qredis_itest(pubsub-fanout integration/pubsub/pubsub-fanout.cpp)
qredis_itest(pubsub-subscribe integration/pubsub/pubsub-subscribe.cpp)
qredis_itest(pubsub-coconsumer-receive integration/pubsub/pubsub-coconsumer-receive.cpp)
qredis_itest(resilience integration/resilience/coro-cancel-and-connection-loss.cpp)
qredis_itest(pubsub-pipeline-desync integration/pubsub/pubsub-pipeline-desync.cpp)
qredis_itest(server-admin-commands integration/server/server-admin-commands.cpp)
qredis_itest(server-introspection integration/server/server-introspection.cpp)
qredis_itest(acl-commands integration/admin/acl-commands.cpp)
qredis_itest(cluster-commands integration/admin/cluster-commands.cpp)
qredis_itest(function-commands integration/admin/function-commands.cpp)
qredis_itest(module-commands integration/admin/module-commands.cpp)

# BENCHMARK — RESP parse + reply codec (daemon-free)
qredis_bench(resp-parse benchmark/parser/resp-parse.bench.cpp)
qredis_bench(reply-codec benchmark/parser/reply-codec.bench.cpp)

# Complete client command/reply batches; no external Redis or background thread.
qb_register_module_benchmark(
        MODULE_NAME redis BENCH_NAME client-roundtrip
        SOURCES benchmark/client/client-roundtrip.bench.cpp
        INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}
        LABELS module:qbm-redis bench client loopback)

# The same SETs sent the usual way and in one one-way batch (Huly QB-902); no external Redis or background thread.
qb_register_module_benchmark(
        MODULE_NAME redis BENCH_NAME oneway-batch
        SOURCES benchmark/client/oneway-batch.bench.cpp
        INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}
        LABELS module:qbm-redis bench client loopback)


# UNIT -- a command that cannot be serialized leaves no handler and no bytes behind (Huly QB-255).
qredis_test(unit serialization-failure unit/commands/serialization-failure.cpp EXTRA_LABELS commands)

# UNIT -- each command decodes every reply Redis documents for it: nil and integer replies included
# (Huly QB-644, QB-652, QB-655).
qredis_test(unit command-reply-types unit/commands/command-reply-types.cpp EXTRA_LABELS commands)

# SYSTEM -- every variadic command in both forms, from every kind of text, and awaited after that text has changed
# (Huly QB-1284). A loopback peer reads the words, no daemon.
qredis_test(system variadic-commands system/connection/variadic-commands.cpp EXTRA_LABELS commands coroutine)

# SYSTEM -- what EXEC answers for a transaction of mixed replies: committed, aborted, refused (Huly QB-1284).
qredis_test(system transaction-replies system/connection/transaction-replies.cpp EXTRA_LABELS commands coroutine)

# SYSTEM -- a view and a handshake's handle that end before the commands given to them are answered: a scan of several pages,
# a transaction (Huly QB-1284). A loopback peer, no daemon.
qredis_test(system view-ends-first system/connection/view-ends-first.cpp EXTRA_LABELS commands coroutine)

# SYSTEM -- a call owns its callback (qb/utility/owned_callable.h): each way to one, with a callback gone before its reply, a
# temporary, std::move, a const name and std::ref (Huly QB-1284, QB-1362). A loopback peer refuses every command, no daemon.
qredis_test(system named-callbacks system/connection/named-callbacks.cpp EXTRA_LABELS commands)

# UNIT -- a build contract: a callback with a state given by name does not compile, and the message says what to write
# (Huly QB-1362). At a call of the retrying() view that is not sent again; its control is the call written as it says.
qb_add_build_contract(MODULE qbm-redis NAME named-callback-with-state
        SOURCE unit/build-contracts/named-callback-with-state.cpp LINK qbm-redis
        CONTROL_DEFINITION QB_CONTRACT_CONTROL LABELS commands
        MESSAGE "a call may change this one, the copy and not your object: give std::ref.name. to keep its state in your object, alive until its last call, or std::move.name. to hand it over")

# SYSTEM -- the client's side of the reconnect contract (Huly QB-126a): the handshake gate, held work,
# terminal disconnect, refusals, the state machine and its notifications. A loopback peer, no daemon.
qredis_test(system reconnect-contract system/connection/reconnect-contract.cpp EXTRA_LABELS coroutine)

# SYSTEM -- what a client or consumer reports of itself: stats(), on_command_complete, latency (Huly QB-134).
qredis_test(system client-stats system/connection/client-stats.cpp EXTRA_LABELS coroutine)
qredis_test(system lifecycle-in-reply-handler system/connection/lifecycle-in-reply-handler.cpp EXTRA_LABELS coroutine)
qredis_test(system await-under-a-handler system/connection/await-under-a-handler.cpp EXTRA_LABELS coroutine)
# Most of it is endpoints that never answer, each waited for until its bound, one after another: 59 s on a CI runner, 86 s on
# Windows, which tells a refused connection after two seconds. The tier above three times the longest (Huly QB-1284).
if (TEST qbm-redis-test-system-await-under-a-handler)
    set_tests_properties(qbm-redis-test-system-await-under-a-handler PROPERTIES TIMEOUT 300)
endif ()

# UNIT -- the command table of stats.h against the command groups' own sources (Huly QB-134).
qredis_test(unit command-traits unit/stats/command-traits.cpp)
qredis_test(unit metrics unit/stats/metrics.cpp EXTRA_LABELS metrics)

# INTEGRATION -- sharded pub/sub against the server under test: SSUBSCRIBE, SPUBLISH, SUNSUBSCRIBE (Huly QB-127).
qredis_itest(pubsub-sharded integration/pubsub/pubsub-sharded.cpp)

# SYSTEM -- the retrying view: what is retried, when, how often, and what never is (Huly QB-133).
qredis_test(system command-retry system/connection/command-retry.cpp EXTRA_LABELS coroutine)

# SYSTEM -- the redirect-following view: MOVED and ASK followed through a node pool, bounded, and what never is
# (Huly QB-129). Loopback peers as the cluster's nodes, no daemon.
qredis_test(system cluster-redirects system/connection/cluster-redirects.cpp EXTRA_LABELS coroutine)

# SYSTEM -- the calls that copied a callback given by name in 3.3.0: a callback of any class, gone before its reply
# (Huly QB-1284). A loopback peer refuses every command, no daemon.
qredis_test(system copied-callbacks system/connection/copied-callbacks.cpp EXTRA_LABELS commands)

# SYSTEM -- a callback that owns the last reference to its client and ends inside the call it is given to: that call touches
# nothing of the client after (Huly QB-1284). A loopback peer that never answers, no daemon.
qredis_test(system callback-ends-in-the-call system/connection/callback-ends-in-the-call.cpp EXTRA_LABELS commands)

# SYSTEM -- a callback that owns the last reference to its client and is told by the loop: it ends once the client's read is
# over (Huly QB-1284). A loopback peer that answers from the same loop, no daemon.
qredis_test(system callback-ends-in-the-loop system/connection/callback-ends-in-the-loop.cpp EXTRA_LABELS commands)

# SYSTEM -- the two misuses of a client that a build with assertions stops on, and the forms that are allowed: await() from a
# coroutine with a command held, a client destroyed by a callback of its own read (Huly QB-1363). A loopback peer, no daemon.
qredis_test(system client-assertions system/connection/client-assertions.cpp EXTRA_LABELS coroutine)

# SYSTEM -- each allocation of a call and of the reading of its reply refused in turn: every command, connect and subscription
# is told once, and the replies keep their commands (Huly QB-1284). A loopback peer on the same thread, no daemon.
qredis_test(system refused-allocations system/connection/refused-allocations.cpp EXTRA_LABELS commands coroutine)

# SYSTEM -- a coroutine of the program's own type destroyed at any step of a command or of a connect(), its wake queued included
# (Huly QB-1292). The steps are driven by qb's qb_test_queued_wake.h. No daemon.
qredis_test(system queued-wake-teardown system/connection/queued-wake-teardown.cpp EXTRA_LABELS commands coroutine)
if (TARGET qbm-redis-test-system-queued-wake-teardown)
    target_include_directories(qbm-redis-test-system-queued-wake-teardown PRIVATE "${QB_ROOT_DIR}/tests/shared")
endif ()

# UNIT, SYSTEM, INTEGRATION -- one-way batches: CLIENT REPLY OFF, the commands, ON, completed at the ON's +OK
# (Huly QB-902). What a batch refuses; the client's side against a scripted loopback server; the real server.
qredis_test(unit oneway-batch unit/commands/oneway-batch.cpp EXTRA_LABELS commands)
qredis_test(system oneway-batch system/connection/oneway-batch.cpp EXTRA_LABELS coroutine)
qredis_itest(oneway-batch integration/connection/oneway-batch.cpp)

# UNIT -- a reply that arrives in several reads is decoded once: the elements each read builds, the bytes it reads
# again, the state between reads, the limits at the length line, and every chunking of a corpus (Huly QB-1284).
qredis_test(unit resp-split-reply unit/parser/resp-split-reply.cpp EXTRA_LABELS parser)

# Compile the public headers as a consumer and every library source with DEBUG=1 (Huly QB-1284).
# The header probe is syntax-checked only. It adds no object to the module or the default build.
add_library(qbm-redis-debug-headers OBJECT EXCLUDE_FROM_ALL unit/debug-macro-headers.cpp)
target_link_libraries(qbm-redis-debug-headers PRIVATE qbm-redis)
qb_add_debug_macro_build_test(MODULE qbm-redis NAME debug-macro-sources
                              TARGETS qbm-redis-debug-headers qbm-redis)
