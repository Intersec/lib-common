###########################################################################
#                                                                         #
# Copyright 2026 INTERSEC SA                                              #
#                                                                         #
# Licensed under the Apache License, Version 2.0 (the "License");         #
# you may not use this file except in compliance with the License.        #
# You may obtain a copy of the License at                                 #
#                                                                         #
#     http://www.apache.org/licenses/LICENSE-2.0                          #
#                                                                         #
# Unless required by applicable law or agreed to in writing, software     #
# distributed under the License is distributed on an "AS IS" BASIS,       #
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.#
# See the License for the specific language governing permissions and     #
# limitations under the License.                                          #
#                                                                         #
###########################################################################

[package]
name = "deps-workspace-hack"
edition.workspace = true
publish.workspace = true

# The crate uses none of its dependencies: it only lists them, so that Cargo
# unifies their features. The workspace lints cannot be combined with an
# override. The crate has no code, so it needs none of them.
[lints.cargo]
unused_dependencies = "allow"

[lib]
path = "lib.rs"
crate-type = ["lib"]

[build-dependencies]
$WORKSPACE_DEPS

[dependencies]
$WORKSPACE_DEPS
