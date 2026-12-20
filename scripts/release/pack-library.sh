#!/usr/bin/env bash
# Makes the folder of the package image naim/libnaim-dev from a build folder:
#
#   /naim                 the installed CMake package Naim
#   /vcpkg                the third-party packages, release part, and their toolchain file
#   /share                a link to /naim/share
#   /scripts              the scripts that the repositories of NAIM share
#   /library.json         commit, branch, origin, version, backend, compiler, vcpkg commit
#
# NAIM_LIBRARY_ORIGIN is "release", "gate" or "local" (the default). The other
# repositories use only the package of a release.
#
# The target naim-package must be complete. The libraries are static: a consumer
# must use the compiler of library.json.
set -euo pipefail

script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
repo_root="$(cd -- "${script_dir}/../.." && pwd)"

if [[ $# != 2 ]]; then
  echo "usage: pack-library.sh <build folder> <new or empty folder>" >&2
  exit 1
fi
origin="${NAIM_LIBRARY_ORIGIN:-local}"
if [[ ! "${origin}" =~ ^(release|gate|local)$ ]]; then
  echo "error: NAIM_LIBRARY_ORIGIN must be release, gate or local, got '${origin}'" >&2
  exit 1
fi
build_dir="$(cd -- "$1" && pwd)"
mkdir -p "$2"
package="$(cd -- "$2" && pwd)"
if [[ -n "$(ls -A "${package}")" ]]; then
  echo "error: ${package} is not empty" >&2
  exit 1
fi

# The scripts that naim-cli and naim-web-ui also use. They have one source: this
# repository. Paths are relative to scripts/.
shared_scripts=(
  ci/main
  ci/capture-main-release-state.sh
  ci/change-base.sh
  ci/check-web-ui-routes.py
  ci/ci-run-summary.sh
  ci/ci-setup-ssh.sh
  ci/ci-stage.sh
  ci/fetch-main-release-report.sh
  ci/harbor-release-retention.sh
  ci/buildhost-shared-paths.sh
  ci/main-control-node-update.sh
  ci/main-deploy-lock.sh
  ci/main-library-rollout.sh
  ci/main-release-common.sh
  ci/pr-workspaces.sh
  ci/prune-builder-cache.sh
  ci/prune-main-release-rollbacks.sh
  ci/register-release-on-main.sh
  ci/release-plan.sh
  ci/rollback-main-release.sh
  ci/verified-merge-tree.sh
  ci/vulkan-builder.Dockerfile
  ci/wait-storage-space.sh
  deploy/naim-inventory.py
  deploy/naim-node-record.py
  deploy/naim-production-env.sh
  release/library-package.sh
  release/pack-library.sh
)

cache_value() {
  local value
  value="$(sed -n "s|^$1:[^=]*=||p" "${build_dir}/CMakeCache.txt")"
  if [[ -z "${value}" ]]; then
    echo "error: ${build_dir} has no $1" >&2
    return 1
  fi
  printf '%s\n' "${value}"
}
cmake_command="$(cache_value CMAKE_COMMAND)"
compiler="$(cache_value CMAKE_CXX_COMPILER)"
toolchain="$(cache_value CMAKE_TOOLCHAIN_FILE)"
vcpkg_installed="$(cache_value VCPKG_INSTALLED_DIR)"
triplet="$(cache_value VCPKG_TARGET_TRIPLET)"
vcpkg_root="${toolchain%/scripts/buildsystems/vcpkg.cmake}"

"${cmake_command}" --install "${build_dir}" --component Naim --prefix "${package}/naim" >/dev/null
ln -s naim/share "${package}/share"

# A *-debug.cmake file checks that the debug library exists, so the two go together.
mkdir -p "${package}/vcpkg/installed" "${package}/vcpkg/scripts/buildsystems"
tar -C "${vcpkg_installed}" -cf - \
  --exclude="${triplet}/debug" --exclude="${triplet}/tools/*/debug" \
  --exclude="${triplet}/share/*-debug.cmake" "${triplet}" |
  tar -C "${package}/vcpkg/installed" -xf -
cp "${toolchain}" "${package}/vcpkg/scripts/buildsystems/"
cp "${vcpkg_root}/.vcpkg-root" "${package}/vcpkg/"

mkdir "${package}/scripts"
tar -C "${repo_root}/scripts" -cf - --exclude=__pycache__ "${shared_scripts[@]}" |
  tar -C "${package}/scripts" -xf -

commit="$(git -C "${repo_root}" rev-parse HEAD)"
# vcpkg can belong to another account of the build host.
vcpkg_commit="$(git -c "safe.directory=${vcpkg_root}" -C "${vcpkg_root}" rev-parse HEAD)"
branch="${NAIM_RELEASE_BRANCH:-$(git -C "${repo_root}" rev-parse --abbrev-ref HEAD)}"
version="$(sed -n 's/^set(PACKAGE_VERSION "\(.*\)")$/\1/p' \
  "${package}"/naim/lib*/cmake/Naim/NaimConfigVersion.cmake)"
python3 - "${package}/library.json" \
  "commit=${commit}" "branch=${branch}" "origin=${origin}" "version=${version}" \
  "backend=$(<"${build_dir}/naim-runtime-backend.txt")" \
  "compiler=$("${compiler}" --version | head -n1)" \
  "triplet=${triplet}" \
  "vcpkg_commit=${vcpkg_commit}" <<'PY'
import json
import sys

values = dict(item.split("=", 1) for item in sys.argv[2:])
empty = [name for name, value in values.items() if not value]
if empty:
    sys.exit(f"error: library.json has no value for {empty}")
with open(sys.argv[1], "w", encoding="utf-8") as file:
    json.dump(values, file, indent=2)
    file.write("\n")
PY
