"""Exercise the actual Conan recipe and CMake RPC selection without downloads.

Only kthbuild's unrelated architecture/build helpers are stubbed. Conan's option,
requirement and component models and all recipe methods under test are real.
"""

import os
from pathlib import Path
import re
import runpy
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest import mock

from conan import ConanFile
from conan.errors import ConanException, ConanInvalidConfiguration

ROOT = Path(__file__).resolve().parents[1]


class BuildHelpers(ConanFile):
    def config_options(self):
        pass

    def configure(self):
        pass


class RpcRecipeTests(unittest.TestCase):
    def recipe(self, backend=None, system="Linux"):
        helpers = SimpleNamespace(
            KnuthConanFileV2=BuildHelpers,
            option_on_off=lambda value: "ON" if value else "OFF",
        )
        with mock.patch.dict(sys.modules, kthbuild=helpers):
            module = runpy.run_path(str(ROOT / "conanfile.py"))
        recipe = module["KthRecipe"]()
        recipe.settings = SimpleNamespace(os=system)
        recipe.cpp_info = recipe.cpp.package
        if backend is not None:
            recipe.options.rpc = backend
        return recipe, module

    def test_default_keeps_jsonrpc(self):
        recipe, _ = self.recipe()
        self.assertEqual(str(recipe.options.rpc), "jsonrpc")

    def test_none_omits_http_dependency_and_consumer_define(self):
        for backend, enabled in (("jsonrpc", True), ("none", False), ("grpc", False), ("capnproto", False)):
            with self.subTest(backend=backend):
                recipe, _ = self.recipe(backend)
                recipe.requirements()
                refs = {requirement.ref.name for requirement in recipe.requires.values()}
                self.assertEqual("llhttp" in refs, enabled)
                recipe.package_info()
                node = recipe.cpp_info.components["node"]
                self.assertEqual("llhttp::llhttp" in node.requires, enabled)
                self.assertEqual("KTH_WITH_RPC" in node.defines, enabled)

    def test_grpc_pulls_its_own_pinned_dependencies_and_nothing_else_does(self):
        grpc_only = {"grpc", "protobuf", "asio-grpc"}
        for backend in ("jsonrpc", "none", "grpc", "capnproto"):
            with self.subTest(backend=backend):
                recipe, _ = self.recipe(backend)
                recipe.requirements()
                recipe.package_info()
                refs = {r.ref.name: r for r in recipe.requires.values()}
                node = recipe.cpp_info.components["node"]
                self.assertEqual(grpc_only <= set(refs), backend == "grpc")
                self.assertEqual("KTH_WITH_GRPC" in node.defines, backend == "grpc")
                # Consumers of the gRPC headers must see the standalone-asio macros;
                # the other backends' defines stay exactly as they were.
                self.assertEqual("KTH_ASIO_STANDALONE" in node.defines, backend in ("grpc", "capnproto"))
                self.assertEqual("ASIO_STANDALONE" in node.defines, backend in ("grpc", "capnproto"))
                self.assertEqual("grpc::grpc++_unsecure" in node.requires, backend == "grpc")
                self.assertEqual("asio-grpc::asio-grpc" in node.requires, backend == "grpc")
                if backend == "grpc":
                    self.assertTrue(refs["grpc"].ref.revision, "grpc must be pinned to a recipe revision")
                    self.assertTrue(refs["asio-grpc"].ref.revision)
                    self.assertTrue(refs["protobuf"].ref.revision)
                    # The kth asio fork must beat asio-grpc's asio/[>=1.17 <2] range.
                    self.assertTrue(refs["asio"].force)
                    self.assertEqual(str(refs["asio"].ref.version), "1.38.3-kth.3")
                    # Existing pins stay put: no openssl is added or overridden here.
                    self.assertNotIn("openssl", refs)
                else:
                    self.assertFalse(refs["asio"].force)

    def test_grpc_build_tools_come_from_the_build_context(self):
        for backend, expected in (("grpc", True), ("jsonrpc", False), ("none", False)):
            with self.subTest(backend=backend):
                recipe, _ = self.recipe(backend)
                tools, tests = [], []
                recipe.tool_requires = tools.append
                recipe.test_requires = tests.append
                recipe.build_requirements()
                self.assertEqual(
                    {"protobuf/<host_version>", "grpc/<host_version>"} <= set(tools), expected)
                self.assertEqual(tests, ["catch2/3.16.1", "nanobench/4.3.11"])

    def test_grpc_configures_asio_backend_and_trims_plugins(self):
        recipe, _ = self.recipe("grpc")
        recipe.configure()
        self.assertEqual(str(recipe.options["asio-grpc/*"].backend), "asio")
        self.assertEqual(str(recipe.options["grpc/*"].python_plugin), "False")

    def test_requirements_are_unique_for_every_backend_and_consensus_value(self):
        # The recipe must not declare a package twice (Conan: "Duplicated
        # requirement"), whatever the combination; grpc+consensus is rejected in
        # configure() before requirements are ever evaluated.
        for backend in ("jsonrpc", "none", "grpc"):
            for consensus in (False, True):
                with self.subTest(backend=backend, consensus=consensus):
                    recipe, _ = self.recipe(backend)
                    recipe.options.consensus = consensus
                    if backend == "grpc" and consensus:
                        with self.assertRaises(ConanInvalidConfiguration):
                            recipe.configure()
                    recipe.requirements()
                    names = [r.ref.name for r in recipe.requires.values()]
                    self.assertEqual(len(names), len(set(names)))
                    self.assertEqual("openssl" in names, consensus)

    def test_grpc_with_consensus_fails_with_the_reason(self):
        recipe, _ = self.recipe("grpc")
        recipe.options.consensus = True
        with mock.patch.object(BuildHelpers, "configure") as base:
            with self.assertRaisesRegex(ConanInvalidConfiguration, "openssl"):
                recipe.configure()
            base.assert_not_called()

    def test_capnproto_pins_host_library_and_build_context_generator(self):
        recipe, module = self.recipe("capnproto")
        pinned = module["CAPNPROTO_REF"]
        self.assertRegex(pinned, r"^capnproto/1\.5\.0#[0-9a-f]{32}$")

        recipe.requirements()
        host = [r for r in recipe.requires.values() if r.ref.name == "capnproto"]
        self.assertEqual(len(host), 1)
        self.assertEqual(f"{host[0].ref.name}/{host[0].ref.version}#{host[0].ref.revision}", pinned)
        # No TLS/gzip: keeps capnproto's openssl<4 range out of the graph.
        self.assertEqual(host[0].options, {"with_openssl": False, "with_zlib": False})

        # The schema compiler is a build-context tool, also when cross compiling.
        recipe.tool_requires = mock.Mock()
        recipe.test_requires = mock.Mock()
        recipe.build_requirements()
        recipe.tool_requires.assert_called_once_with(
            pinned, options={"with_openssl": False, "with_zlib": False})

        recipe.package_info()
        node = recipe.cpp_info.components["node"]
        self.assertIn("capnproto::capnp-rpc", node.requires)
        self.assertIn("KTH_WITH_CAPNPROTO_RPC", node.defines)
        self.assertIn("KTH_ASIO_STANDALONE", node.defines)
        self.assertIn("ASIO_STANDALONE", node.defines)
        self.assertNotIn("KTH_WITH_RPC", node.defines)
        self.assertNotIn("llhttp::llhttp", node.requires)

    def test_other_backends_have_no_capnproto(self):
        for backend in ("jsonrpc", "none", "grpc"):
            with self.subTest(backend=backend):
                recipe, _ = self.recipe(backend)
                recipe.requirements()
                recipe.tool_requires = mock.Mock()
                recipe.test_requires = mock.Mock()
                recipe.build_requirements()
                self.assertNotIn("capnproto", {r.ref.name for r in recipe.requires.values()})
                # gRPC brings its own generators; none of them is capnproto's.
                tools = [str(call.args[0]) for call in recipe.tool_requires.call_args_list]
                self.assertFalse([tool for tool in tools if tool.startswith("capnproto")])
                recipe.package_info()
                node = recipe.cpp_info.components["node"]
                self.assertNotIn("KTH_WITH_CAPNPROTO_RPC", node.defines)
                self.assertNotIn("capnproto::capnp-rpc", node.requires)

    def test_lockfile_pins_capnproto_for_both_contexts(self):
        import json
        lock = json.loads((ROOT / "conan.lock").read_text())
        for key in ("requires", "build_requires"):
            with self.subTest(key=key):
                entries = [e for e in lock[key] if e.startswith("capnproto/1.5.0#50b2e14c")]
                self.assertEqual(len(entries), 1)

    def test_toolchain_passes_backend_name_instead_of_truthiness(self):
        for backend in ("jsonrpc", "none", "grpc", "capnproto"):
            with self.subTest(backend=backend):
                recipe, module = self.recipe(backend)
                toolchain = SimpleNamespace(variables={}, generate=mock.Mock())
                with mock.patch.object(BuildHelpers, "cmake_toolchain_basis",
                                       return_value=toolchain, create=True), \
                     mock.patch.dict(module["KthRecipe"].generate.__globals__,
                                     CMakeDeps=mock.Mock()):
                    recipe.generate()
                self.assertEqual(toolchain.variables["KTH_RPC_BACKEND"], backend)
                self.assertNotIn("KTH_WITH_RPC", toolchain.variables)
                self.assertNotIn("KTH_WITH_GRPC", toolchain.variables)

    def test_capnproto_is_a_configurable_backend(self):
        recipe, _ = self.recipe("capnproto")
        with mock.patch.object(BuildHelpers, "configure") as base:
            recipe.configure()
            base.assert_called_once()

    def test_emscripten_disables_rpc(self):
        # As Conan runs it: config_options(), then the caller's options, then
        # configure(). The caller's backend arrives after config_options().
        for backend in ("jsonrpc", "none", "grpc", "capnproto"):
            with self.subTest(backend=backend):
                recipe, _ = self.recipe(system="Emscripten")
                recipe.config_options()
                recipe.options.rpc = backend
                recipe.configure()
                self.assertEqual(str(recipe.options.rpc), "none")
                recipe.requirements()
                refs = {r.ref.name for r in recipe.requires.values()}
                self.assertNotIn("llhttp", refs)
                self.assertNotIn("capnproto", refs)
                recipe.tool_requires = mock.Mock()
                recipe.test_requires = mock.Mock()
                recipe.build_requirements()
                recipe.tool_requires.assert_not_called()
                recipe.package_info()
                self.assertNotIn("KTH_WITH_RPC", recipe.cpp_info.components["node"].defines)
                self.assertNotIn("KTH_WITH_GRPC", recipe.cpp_info.components["node"].defines)
                self.assertFalse({"grpc", "protobuf", "asio-grpc"} &
                                 {r.ref.name for r in recipe.requires.values()})
                self.assertNotIn("KTH_WITH_CAPNPROTO_RPC", recipe.cpp_info.components["node"].defines)

    def test_invalid_or_old_boolean_options_are_rejected(self):
        for backend in ("grcp", "", "True", "False", True, False):
            with self.subTest(backend=backend):
                recipe, _ = self.recipe()
                with self.assertRaises(ConanException):
                    recipe.options.rpc = backend


class RpcCMakeTests(unittest.TestCase):
    def configure(self, *options, build=None):
        if build is None:
            directory = tempfile.TemporaryDirectory()
            self.addCleanup(directory.cleanup)
            build = Path(directory.name)
        result = subprocess.run(
            [os.environ.get("CMAKE_COMMAND", "cmake"), "-S", str(ROOT),
             "-B", str(build), "-DCMAKE_DISABLE_FIND_PACKAGE_gmp=TRUE", *options],
            capture_output=True, text=True, timeout=60,
        )
        return result, build

    def test_invalid_backends_are_rejected_before_dependencies(self):
        for backend, diagnostic in (("", "Invalid RPC backend"),
                                    ("grcp", "Invalid RPC backend")):
            with self.subTest(backend=backend):
                result, _ = self.configure("-DKTH_RPC_BACKEND=" + backend)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(diagnostic, result.stdout + result.stderr)
                self.assertNotIn("Knuth: Cryptocurrency:", result.stdout)
                self.assertNotIn("Knuth: Mempool backend:", result.stdout)
                self.assertNotIn("Knuth: RPC backend:", result.stdout)

    def test_default_legacy_normal_variable_and_wasm_selection(self):
        for setup, options, expected in (
            # Fields: backend; KTH_WITH_RPC; KTH_WITH_GRPC; KTH_WITH_CAPNPROTO_RPC; cached.
            # No toolchain and no selector: no RPC, as before the selector.
            ("", [], "none;OFF;OFF;OFF;none"),
            ("", ["-DKTH_RPC_BACKEND=jsonrpc"], "jsonrpc;ON;OFF;OFF;jsonrpc"),
            ("", ["-DKTH_WITH_RPC=ON"], "jsonrpc;ON;OFF;OFF;jsonrpc"),
            ("", ["-DKTH_WITH_RPC=OFF"], "none;OFF;OFF;OFF;none"),
            ('set(KTH_RPC_BACKEND none)\n', [], "none;OFF;OFF;OFF;none"),
            ("", ["-DKTH_RPC_BACKEND=grpc"], "grpc;OFF;ON;OFF;grpc"),
            ("", ["-DKTH_RPC_BACKEND=capnproto"], "capnproto;OFF;OFF;ON;capnproto"),
            ("", ["-DCMAKE_SYSTEM_NAME=Emscripten", "-DKTH_RPC_BACKEND=grpc"],
             "none;OFF;OFF;OFF;grpc"),
            ("", ["-DCMAKE_SYSTEM_NAME=Emscripten", "-DKTH_RPC_BACKEND=capnproto"],
             "none;OFF;OFF;OFF;capnproto"),
        ):
            with self.subTest(setup=setup, options=options), tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                (root / "CMakeLists.txt").write_text(
                    "cmake_minimum_required(VERSION 3.22)\nproject(selection NONE)\n"
                    + setup + f'include("{ROOT / "cmake/KthRpcBackend.cmake"}")\n'
                    'get_property(cached CACHE KTH_RPC_BACKEND PROPERTY VALUE)\n'
                    'file(WRITE "${CMAKE_BINARY_DIR}/selected" '
                    '"${KTH_RPC_BACKEND};${KTH_WITH_RPC};${KTH_WITH_GRPC};${KTH_WITH_CAPNPROTO_RPC};${cached}")\n'
                )
                result = subprocess.run(
                    [os.environ.get("CMAKE_COMMAND", "cmake"), "-S", str(root),
                     "-B", str(root / "build"), *options],
                    capture_output=True, text=True, timeout=30,
                )
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertEqual((root / "build/selected").read_text(), expected)

    def test_node_target_tracks_backend_when_reconfigured(self):
        # Configure the real node target with imported dependency placeholders.
        # This checks actual source/link/define selection, not copied CMake logic.
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "llhttpConfig.cmake").write_text(
                "add_library(llhttp::llhttp INTERFACE IMPORTED)\n"
            )
            # Stands in for Conan's CapnProto package: the imported target and
            # CAPNP_GENERATE_CPP (which would run the build machine's capnp).
            (root / "CapnProtoConfig.cmake").write_text(
                "add_library(CapnProto::capnp-rpc INTERFACE IMPORTED)\n"
                "function(capnp_generate_cpp SOURCES HEADERS)\n"
                '  set(source "${CAPNPC_OUTPUT_DIR}/kth/rpc/v1/chain.capnp.c++")\n'
                '  set(header "${CAPNPC_OUTPUT_DIR}/kth/rpc/v1/chain.capnp.h")\n'
                "  set_source_files_properties(${source} ${header} PROPERTIES GENERATED TRUE)\n"
                "  set(${SOURCES} ${source} PARENT_SCOPE)\n"
                "  set(${HEADERS} ${header} PARENT_SCOPE)\n"
                "endfunction()\n"
            )
            (root / "CMakeLists.txt").write_text(
                "cmake_minimum_required(VERSION 3.22)\nproject(selection LANGUAGES C CXX)\n"
                "include(CheckCXXCompilerFlag)\n"
                f'list(APPEND CMAKE_MODULE_PATH "{ROOT / "ci_utils/cmake"}")\n'
                "add_library(blockchain::blockchain INTERFACE IMPORTED)\n"
                "add_library(network::network INTERFACE IMPORTED)\n"
                "set(ENABLE_TEST OFF)\n"
                f'add_subdirectory("{ROOT / "src/node"}" node)\n'
                'get_target_property(sources node SOURCES)\n'
                'get_target_property(links node INTERFACE_LINK_LIBRARIES)\n'
                'get_target_property(defines node INTERFACE_COMPILE_DEFINITIONS)\n'
                'file(WRITE "${CMAKE_BINARY_DIR}/selected" "${sources}\\n${links}\\n${defines}")\n'
            )
            for backend in ("jsonrpc", "none", "capnproto", "jsonrpc", "capnproto", "none"):
                result = subprocess.run(
                    [os.environ.get("CMAKE_COMMAND", "cmake"), "-S", str(root),
                     "-B", str(root / "build"), f"-DKTH_RPC_BACKEND={backend}",
                     f"-Dllhttp_DIR={root}", f"-DCapnProto_DIR={root}"],
                    capture_output=True, text=True, timeout=60,
                )
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                sources, links, defines = (root / "build/selected").read_text().splitlines()
                with self.subTest(backend=backend):
                    json = backend == "jsonrpc"
                    capnp = backend == "capnproto"
                    self.assertEqual("src/rpc/server.cpp" in sources, json)
                    self.assertEqual("src/rpc/methods.cpp" in sources, json)
                    self.assertEqual("llhttp::llhttp" in links, json)
                    self.assertEqual("KTH_WITH_RPC" in defines, json)
                    self.assertEqual("src/capnp_rpc/server.cpp" in sources, capnp)
                    self.assertEqual("src/capnp_rpc/kj_service.cpp" in sources, capnp)
                    self.assertEqual("src/capnp_rpc/chain_reader.cpp" in sources, capnp)
                    self.assertEqual("chain.capnp.c++" in sources, capnp)
                    self.assertEqual("CapnProto::capnp-rpc" in links, capnp)
                    self.assertEqual("KTH_WITH_CAPNPROTO_RPC" in defines, capnp)

    def test_node_target_selects_grpc_sources_without_json_rpc(self):
        # The real node target configured per backend, with imported placeholders
        # for the gRPC stack and fake generator executables (configure only).
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "gRPCConfig.cmake").write_text(
                "add_library(gRPC::grpc++_unsecure INTERFACE IMPORTED)\n")
            (root / "protobuf-config.cmake").write_text(
                "add_library(protobuf::libprotobuf INTERFACE IMPORTED)\n")
            (root / "asio-grpc-config.cmake").write_text(
                "add_library(asio-grpc::asio-grpc INTERFACE IMPORTED)\n")
            (root / "llhttpConfig.cmake").write_text(
                "add_library(llhttp::llhttp INTERFACE IMPORTED)\n")
            (root / "fmt-config.cmake").write_text(
                "add_library(fmt::fmt-header-only INTERFACE IMPORTED)\n")
            for tool in ("protoc", "grpc_cpp_plugin"):
                (root / tool).write_text("#!/bin/sh\n")
                (root / tool).chmod(0o755)
            (root / "CMakeLists.txt").write_text(
                "cmake_minimum_required(VERSION 3.22)\nproject(selection LANGUAGES C CXX)\n"
                "include(CheckCXXCompilerFlag)\n"
                f'list(APPEND CMAKE_MODULE_PATH "{ROOT / "ci_utils/cmake"}")\n'
                "add_library(blockchain::blockchain INTERFACE IMPORTED)\n"
                "add_library(network::network INTERFACE IMPORTED)\n"
                "set(ENABLE_TEST OFF)\n"
                f'add_subdirectory("{ROOT / "src/node"}" node)\n'
                'get_target_property(sources node SOURCES)\n'
                'get_target_property(links node INTERFACE_LINK_LIBRARIES)\n'
                'get_target_property(defines node INTERFACE_COMPILE_DEFINITIONS)\n'
                'file(WRITE "${CMAKE_BINARY_DIR}/selected" "${sources}\\n${links}\\n${defines}\\n'
                '${KTH_RPC_BACKEND}\\n")\n'
            )
            for backend, grpc, json in (("grpc", True, False), ("jsonrpc", False, True),
                                        ("none", False, False), ("grpc", True, False)):
                result = subprocess.run(
                    [os.environ.get("CMAKE_COMMAND", "cmake"), "-S", str(root),
                     "-B", str(root / "build"), f"-DKTH_RPC_BACKEND={backend}",
                     f"-DgRPC_DIR={root}", f"-Dprotobuf_DIR={root}", f"-Dasio-grpc_DIR={root}",
                     f"-Dllhttp_DIR={root}", f"-Dfmt_DIR={root}", f"-DKTH_PROTOC={root / 'protoc'}",
                     f"-DKTH_GRPC_CPP_PLUGIN={root / 'grpc_cpp_plugin'}"],
                    capture_output=True, text=True, timeout=60,
                )
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                sources, links, defines, selected = (root / "build/selected").read_text().splitlines()
                with self.subTest(backend=backend):
                    for name in ("transport", "chain_handlers", "server"):
                        self.assertEqual(f"src/grpc_rpc/{name}.cpp" in sources, grpc)
                    self.assertEqual("node.grpc.pb.cc" in sources, grpc)
                    self.assertEqual("gRPC::grpc++_unsecure" in links, grpc)
                    self.assertEqual("protobuf::libprotobuf" in links, grpc)
                    self.assertEqual("asio-grpc::asio-grpc" in links, grpc)
                    self.assertEqual("KTH_WITH_GRPC" in defines, grpc)
                    self.assertEqual("KTH_WITH_RPC" in defines, json)
                    self.assertEqual("src/rpc/server.cpp" in sources, json)
                    self.assertEqual("llhttp::llhttp" in links, json)
                    self.assertEqual(selected, backend)

    def test_grpc_configure_fails_clearly_without_generator_tools(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            for name, target in (("gRPC", "gRPC::grpc++_unsecure"), ("protobuf", "protobuf::libprotobuf"),
                                 ("asio-grpc", "asio-grpc::asio-grpc")):
                config = "gRPCConfig.cmake" if name == "gRPC" else f"{name}-config.cmake"
                (root / config).write_text(f"add_library({target} INTERFACE IMPORTED)\n")
            (root / "CMakeLists.txt").write_text(
                "cmake_minimum_required(VERSION 3.22)\nproject(selection LANGUAGES C CXX)\n"
                "include(CheckCXXCompilerFlag)\n"
                f'list(APPEND CMAKE_MODULE_PATH "{ROOT / "ci_utils/cmake"}")\n'
                "add_library(blockchain::blockchain INTERFACE IMPORTED)\n"
                "add_library(network::network INTERFACE IMPORTED)\n"
                "set(ENABLE_TEST OFF)\n"
                f'add_subdirectory("{ROOT / "src/node"}" node)\n'
            )
            result = subprocess.run(
                [os.environ.get("CMAKE_COMMAND", "cmake"), "-S", str(root), "-B", str(root / "build"),
                 "-DKTH_RPC_BACKEND=grpc", f"-DgRPC_DIR={root}", f"-Dprotobuf_DIR={root}",
                 f"-Dasio-grpc_DIR={root}", "-DCMAKE_PROGRAM_PATH=/nonexistent",
                 "-DKTH_PROTOC=KTH_PROTOC-NOTFOUND"],
                capture_output=True, text=True, timeout=60,
            )
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("KTH_PROTOC", result.stdout + result.stderr)

    def test_legacy_flag_on_reconfigure_is_taken_or_refused(self):
        # A later -DKTH_WITH_RPC=... is never silently ignored: one that agrees
        # with the backend is taken, one that contradicts it fails.
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "CMakeLists.txt").write_text(
                "cmake_minimum_required(VERSION 3.20)\nproject(rpc NONE)\n"
                f'include("{ROOT / "cmake/KthRpcBackend.cmake"}")\n'
                'file(WRITE "${CMAKE_BINARY_DIR}/selected" '
                '"${KTH_RPC_BACKEND};${KTH_WITH_RPC}")\n'
            )
            for options, expected in (
                (["-DKTH_RPC_BACKEND=jsonrpc"], "jsonrpc;ON"),
                (["-DKTH_WITH_RPC=OFF"], None),
                (["-DKTH_RPC_BACKEND=none"], "none;OFF"),
                ([], "none;OFF"),
                (["-DKTH_WITH_RPC=ON"], None),
                (["-DKTH_WITH_RPC=OFF"], "none;OFF"),
                (["-DKTH_RPC_BACKEND=jsonrpc", "-DKTH_WITH_RPC=ON"], "jsonrpc;ON"),
            ):
                with self.subTest(options=options):
                    result = subprocess.run(
                        [os.environ.get("CMAKE_COMMAND", "cmake"), "-S", str(root),
                         "-B", str(root / "build"), *options],
                        capture_output=True, text=True, timeout=30,
                    )
                    if expected is None:
                        self.assertNotEqual(result.returncode, 0)
                        self.assertIn("contradicts", result.stdout + result.stderr)
                        continue
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                    self.assertEqual((root / "build/selected").read_text(), expected)


class RpcParityTests(unittest.TestCase):
    """Keep the typed backends, their schemas, their docs and the equivalence
    table in docs/json-rpc.md in agreement."""

    @staticmethod
    def _extract_brace_block(text, header_pattern):
        match = re.search(header_pattern, text)
        if match is None:
            raise AssertionError(f"Missing block matching {header_pattern!r}")
        start = text.find("{", match.start())
        depth = 0
        for index in range(start, len(text)):
            ch = text[index]
            if ch == "{":
                depth += 1
            elif ch == "}":
                depth -= 1
                if depth == 0:
                    return text[start + 1:index]
        raise AssertionError(f"Unclosed block matching {header_pattern!r}")

    @staticmethod
    def _parse_markdown_table(text, heading):
        pos = text.find(heading)
        if pos < 0:
            raise AssertionError(f"Missing heading {heading!r}")
        rows = []
        in_table = False
        for line in text[pos + len(heading):].splitlines():
            stripped = line.strip()
            if stripped.startswith("|") and stripped.endswith("|"):
                in_table = True
                rows.append([cell.strip() for cell in stripped.strip("|").split("|")])
            elif in_table:
                break
        if len(rows) < 3:
            raise AssertionError(f"Missing table under {heading!r}")
        # Skip header and separator rows.
        return rows[2:]

    @staticmethod
    def _first_backtick(cell):
        match = re.search(r"`([^`]+)`", cell)
        return match.group(1) if match else None

    def test_backends_docs_and_equivalence_table_match(self):
        methods_cpp = (ROOT / "src/node/src/rpc/methods.cpp").read_text()
        register_body = self._extract_brace_block(
            methods_cpp, r"void\s+register_builtin_methods\s*\([^)]*\)\s*\{"
        )
        jsonrpc_methods = set(re.findall(r'\bd\.add\("([^"]+)"', register_body))
        self.assertTrue(jsonrpc_methods)
        for expected in (
            "sendrawtransaction",
            "getblocktemplate",
            "getblocktemplatelight",
            "submitblock",
            "submitblocklight",
        ):
            self.assertIn(expected, jsonrpc_methods)

        proto = (ROOT / "src/node/proto/kth/rpc/v1/node.proto").read_text()
        proto_clean = re.sub(r"//.*", "", proto)
        service_body = self._extract_brace_block(
            proto_clean, r"\bservice\s+NodeService\s*\{"
        )
        proto_methods = set(re.findall(r"\brpc\s+([A-Za-z0-9_]+)\s*\(", service_body))
        self.assertTrue(proto_methods)

        transport = (ROOT / "src/node/src/grpc_rpc/transport.cpp").read_text()
        aliases = dict(re.findall(
            r"\busing\s+([A-Za-z0-9_]+)\s*=\s*call<&v1::NodeService::AsyncService::Request([A-Za-z0-9_]+)>\s*;",
            transport,
        ))
        serve_all_body = self._extract_brace_block(
            transport, r"::asio::awaitable<void>\s+serve_all\s*\(\s*\)\s*\{"
        )
        registered_aliases = re.findall(
            r"\bregister_(?:method|stream)<([A-Za-z0-9_]+)>", serve_all_body
        )
        self.assertEqual(set(registered_aliases) - set(aliases), set())
        transport_methods = {aliases[alias] for alias in registered_aliases}
        self.assertEqual(transport_methods, proto_methods)

        grpc_doc = (ROOT / "docs/grpc.md").read_text()
        grpc_doc_rows = self._parse_markdown_table(grpc_doc, "## API (v1)")
        grpc_doc_methods = {self._first_backtick(row[0]) for row in grpc_doc_rows}
        self.assertNotIn(None, grpc_doc_methods)
        self.assertEqual(grpc_doc_methods, proto_methods)

        capnp = (ROOT / "src/node/schema/kth/rpc/v1/chain.capnp").read_text()
        capnp_clean = re.sub(r"#.*", "", capnp)
        chain_iface = self._extract_brace_block(
            capnp_clean, r"\binterface\s+Chain\b[^{]*\{"
        )
        capnp_chain_methods = set(re.findall(
            r"^\s*([A-Za-z0-9_]+)\s*@\d+\s*\(", chain_iface, re.M
        ))
        self.assertTrue(capnp_chain_methods)

        kj_service = (ROOT / "src/node/src/capnp_rpc/kj_service.cpp").read_text()
        chain_server_body = self._extract_brace_block(
            kj_service, r"\bclass\s+chain_server\b[^{]*\{"
        )
        capnp_server_methods = set(re.findall(
            r"kj::Promise<void>\s+([A-Za-z0-9_]+)\s*\([^)]*\)\s*override",
            chain_server_body,
        ))
        self.assertEqual(capnp_server_methods, capnp_chain_methods)

        capnp_doc = (ROOT / "docs/capnproto-rpc.md").read_text()
        capnp_doc_rows = self._parse_markdown_table(capnp_doc, "## API (v1)")
        capnp_doc_methods = {
            (self._first_backtick(row[0]) or "").split("(", 1)[0]
            for row in capnp_doc_rows
        }
        self.assertNotIn("", capnp_doc_methods)
        self.assertEqual(capnp_doc_methods, capnp_chain_methods)

        json_doc = (ROOT / "docs/json-rpc.md").read_text()
        eq_rows = self._parse_markdown_table(json_doc, "### Typed counterparts")
        eq_grpc = set()
        eq_capnp = set()
        for row in eq_rows:
            self.assertEqual(len(row), 3, f"Expected 3 columns in row {row!r}")
            json_cell, grpc_cell, capnp_cell = row
            json_name = self._first_backtick(json_cell)
            if json_name is not None:
                self.assertIn(json_name, jsonrpc_methods)
            else:
                self.assertTrue(
                    json_cell.startswith("—") and len(json_cell) > 1,
                    f"Missing JSON-RPC entry must explain why: {json_cell!r}",
                )

            grpc_name = self._first_backtick(grpc_cell)
            if grpc_name is not None:
                eq_grpc.add(grpc_name)
            else:
                self.assertTrue(
                    grpc_cell.startswith("—") and len(grpc_cell) > 1,
                    f"Missing gRPC entry must explain why: {grpc_cell!r}",
                )

            capnp_name = self._first_backtick(capnp_cell)
            if capnp_name is not None:
                eq_capnp.add(capnp_name.split("(", 1)[0])
            else:
                self.assertTrue(
                    capnp_cell.startswith("—") and len(capnp_cell) > 1,
                    f"Missing Cap'n Proto entry must explain why: {capnp_cell!r}",
                )

        self.assertEqual(eq_grpc, proto_methods)
        self.assertEqual(eq_capnp, capnp_chain_methods)

        template_iface = self._extract_brace_block(
            capnp_clean, r"\binterface\s+MiningTemplate\b[^{]*\{"
        )
        capnp_template_methods = set(re.findall(
            r"^\s*([A-Za-z0-9_]+)\s*@\d+\s*\(", template_iface, re.M
        ))
        self.assertTrue(capnp_template_methods)

        template_server_body = self._extract_brace_block(
            kj_service, r"\bclass\s+mining_template_server\b[^{]*\{"
        )
        capnp_template_server_methods = set(re.findall(
            r"kj::Promise<void>\s+([A-Za-z0-9_]+)\s*\([^)]*\)\s*override",
            template_server_body,
        ))
        self.assertEqual(capnp_template_server_methods, capnp_template_methods)

        template_doc_rows = self._parse_markdown_table(capnp_doc, "### MiningTemplate")
        template_doc_methods = {
            (self._first_backtick(row[0]) or "").split("(", 1)[0]
            for row in template_doc_rows
        }
        self.assertNotIn("", template_doc_methods)
        self.assertEqual(template_doc_methods, capnp_template_methods)


if __name__ == "__main__":
    unittest.main()
