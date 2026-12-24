#!/usr/bin/env bash
#
# Set up an Ubuntu 22.04 (amd64) host to run the sonic-swss DVS/VS tests.
#
# The host dependencies are installed by the same tool and declarative package
# lists that CI uses for its VS-test host (sonic-swss-common/ci/buildenv_setup
# with sonic-swss build-env/), so a local host matches the CI environment.
#
# Run as a regular user with sudo rights (or as root). Re-running is safe.

set -Eeuo pipefail

SCRIPT_NAME="$(basename "$0")"
REPO_DIR="$(cd "$(dirname "$(readlink -f "$0")")/.." && pwd)"
readonly SCRIPT_NAME REPO_DIR

readonly SUPPORTED_OS_ID="ubuntu"
readonly SUPPORTED_OS_VERSION="22.04"
readonly SUPPORTED_ARCH="amd64"
# CI installs the Debian Bookworm builds of the SONiC common libraries (for
# example libyang3) on its Ubuntu 22.04 test host. The Trixie builds need a
# newer glibc than Ubuntu 22.04 provides.
readonly ARTIFACT_DEBIAN_VERSION="bookworm"
readonly HOST_OS="ubuntu-22.04"
readonly AZP_ORG_URL="https://dev.azure.com/mssonic"
readonly SWSS_COMMON_URL="https://github.com/sonic-net/sonic-swss-common"
# buildenv_setup post-install hooks expect sonic-swss-common at this path.
readonly SWSS_COMMON_DIR="/tmp/sw-common"
readonly VS_IMAGE_URL_BASE="https://sonic-build.azurewebsites.net/api/sonic/artifacts"
readonly KERNEL_MODULES=(team vrf macsec)

BRANCH="master"
SWSS_COMMON_REF=""
DRY_RUN=false
ASSUME_YES=false
VS_IMAGE_FILE=""
DOWNLOAD_VS_IMAGE=false
VS_TAG=""
SKIP_OS_CHECK=false
SKIP_DOCKER_CHECK=false
SKIP_KERNEL_MODULES=false
SWSS_COMMON_CHECKOUT="$SWSS_COMMON_DIR"
CLEANUP_DIRS=()
LOADED_IMAGE=""
BOOTSTRAP_MISSING=()

log()  { printf '\n==> %s\n' "$*"; }
info() { printf '    %s\n' "$*"; }
warn() { printf '\nWARNING: %s\n' "$*" >&2; }
die()  { printf '\nERROR: %s\n' "$*" >&2; exit 1; }

as_root() {
    if [[ $EUID -eq 0 ]]; then
        "$@"
    else
        sudo "$@"
    fi
}

on_error() {
    printf '\nERROR: %s failed at line %s: %s\n' "$SCRIPT_NAME" "$1" "$2" >&2
    printf 'Fix the problem above and re-run the script; completed steps are skipped or repeated safely.\n' >&2
}
trap 'on_error "$LINENO" "$BASH_COMMAND"' ERR
cleanup() {
    local dir
    for dir in "${CLEANUP_DIRS[@]+"${CLEANUP_DIRS[@]}"}"; do
        rm -rf "$dir"
    done
}
trap cleanup EXIT

usage() {
    cat <<EOF
Usage: tests/$SCRIPT_NAME [options]

Set up this host to run the sonic-swss DVS/VS tests, using the same packages
and SONiC build artifacts as the CI VS-test host.

Supported host: Ubuntu $SUPPORTED_OS_VERSION ($SUPPORTED_ARCH) only.

Options:
  -b, --branch BRANCH       Branch used to pick SONiC build artifacts and the
                            docker-sonic-vs image (default: master)
      --swss-common-ref REF sonic-swss-common branch or tag that provides
                            buildenv_setup (default: same as --branch)
  -n, --dry-run             Show what would be installed; change nothing
  -y, --yes                 Do not ask for confirmation (non-interactive use)
      --download-vs-image   Download the latest docker-sonic-vs.gz for BRANCH
                            and load it into Docker
      --vs-image FILE       Load docker-sonic-vs from a local docker-sonic-vs.gz
                            (for example one built from your own changes)
      --vs-tag NAME:TAG     Also tag the loaded image as NAME:TAG; run pytest
                            with --imgname=NAME:TAG to use it
      --skip-os-check       Continue on a host other than Ubuntu $SUPPORTED_OS_VERSION
                            (unsupported; installation may fail)
      --skip-docker-check   Do not verify that Docker is usable
      --skip-kernel-modules Do not load or build the ${KERNEL_MODULES[*]} kernel modules
  -h, --help                Show this help

Examples:
  # Install the test dependencies and the latest master docker-sonic-vs image
  tests/$SCRIPT_NAME --download-vs-image

  # Install the dependencies and load an image built from your own changes
  tests/$SCRIPT_NAME --vs-image ~/docker-sonic-vs.gz --vs-tag docker-sonic-vs:my-change
EOF
}

require_value() {
    [[ $# -ge 2 && -n "$2" && "$2" != -* ]] || { usage >&2; die "Option $1 requires a value."; }
}

parse_args() {
    while [[ $# -gt 0 ]]; do
        case "$1" in
            -b|--branch)           require_value "$@"; BRANCH="$2"; shift 2 ;;
            --swss-common-ref)     require_value "$@"; SWSS_COMMON_REF="$2"; shift 2 ;;
            -n|--dry-run)          DRY_RUN=true; shift ;;
            -y|--yes)              ASSUME_YES=true; shift ;;
            --download-vs-image)   DOWNLOAD_VS_IMAGE=true; shift ;;
            --vs-image)            require_value "$@"; VS_IMAGE_FILE="$2"; shift 2 ;;
            --vs-tag)              require_value "$@"; VS_TAG="$2"; shift 2 ;;
            --skip-os-check)       SKIP_OS_CHECK=true; shift ;;
            --skip-docker-check)   SKIP_DOCKER_CHECK=true; shift ;;
            --skip-kernel-modules) SKIP_KERNEL_MODULES=true; shift ;;
            -h|--help)             usage; exit 0 ;;
            *)                     usage >&2; die "Unknown option: $1" ;;
        esac
    done

    SWSS_COMMON_REF="${SWSS_COMMON_REF:-$BRANCH}"

    if [[ "$DOWNLOAD_VS_IMAGE" == true && -n "$VS_IMAGE_FILE" ]]; then
        die "Use either --download-vs-image or --vs-image, not both."
    fi
    if [[ -n "$VS_TAG" && "$DOWNLOAD_VS_IMAGE" == false && -z "$VS_IMAGE_FILE" ]]; then
        die "--vs-tag requires --download-vs-image or --vs-image."
    fi
    if [[ -n "$VS_IMAGE_FILE" ]]; then
        [[ -f "$VS_IMAGE_FILE" ]] || die "VS image file not found: $VS_IMAGE_FILE"
        VS_IMAGE_FILE="$(readlink -f "$VS_IMAGE_FILE")"
    fi
    if [[ ( "$DOWNLOAD_VS_IMAGE" == true || -n "$VS_IMAGE_FILE" ) && "$SKIP_DOCKER_CHECK" == true ]]; then
        die "Loading a docker-sonic-vs image requires Docker; do not combine it with --skip-docker-check."
    fi
}

confirm() {
    [[ "$ASSUME_YES" == true ]] && return 0
    if [[ ! -t 0 ]]; then
        die "$1 Re-run with --yes to continue without a prompt."
    fi
    local answer
    read -r -p "$1 [y/N] " answer
    [[ "$answer" =~ ^[Yy]([Ee][Ss])?$ ]] || die "Aborted by user."
}

check_os() {
    log "Checking host OS"
    local os_id="unknown" os_version="unknown" os_name="unknown" arch
    if [[ -r /etc/os-release ]]; then
        # shellcheck disable=SC1091
        os_id="$(. /etc/os-release && echo "${ID:-unknown}")"
        # shellcheck disable=SC1091
        os_version="$(. /etc/os-release && echo "${VERSION_ID:-unknown}")"
        # shellcheck disable=SC1091
        os_name="$(. /etc/os-release && echo "${PRETTY_NAME:-unknown}")"
    fi
    arch="$(dpkg --print-architecture 2>/dev/null || uname -m)"
    info "Detected: $os_name ($arch)"

    if [[ "$os_id" == "$SUPPORTED_OS_ID" && "$os_version" == "$SUPPORTED_OS_VERSION" && "$arch" == "$SUPPORTED_ARCH" ]]; then
        return 0
    fi

    local msg="This script supports only Ubuntu $SUPPORTED_OS_VERSION ($SUPPORTED_ARCH), which is the CI VS-test host.
The prebuilt SONiC packages it installs (libswsscommon, libyang3, ...) are built
for Ubuntu $SUPPORTED_OS_VERSION / Debian $ARTIFACT_DEBIAN_VERSION libraries and can fail to install on other hosts."
    if [[ "$SKIP_OS_CHECK" == true ]]; then
        warn "$msg
Continuing because --skip-os-check was given."
        return 0
    fi
    die "$msg
Use an Ubuntu $SUPPORTED_OS_VERSION $SUPPORTED_ARCH VM, or pass --skip-os-check to try anyway (unsupported)."
}

check_sudo() {
    log "Checking sudo access"
    if [[ $EUID -eq 0 ]]; then
        if ! command -v sudo >/dev/null 2>&1; then
            # buildenv_setup runs its commands through sudo, even as root.
            if [[ "$DRY_RUN" == true ]]; then
                info "Would install sudo (required by buildenv_setup)"
                return 0
            fi
            apt-get update
            env DEBIAN_FRONTEND=noninteractive apt-get install -y sudo
        fi
        info "Running as root"
        return 0
    fi
    command -v sudo >/dev/null 2>&1 || die "sudo is not installed. Install it or run this script as root."
    sudo -v || die "This script needs sudo rights to install packages."
    info "sudo access confirmed"
}

check_docker() {
    if [[ "$SKIP_DOCKER_CHECK" == true ]]; then
        log "Skipping Docker check (--skip-docker-check)"
        return 0
    fi
    log "Checking Docker"
    command -v docker >/dev/null 2>&1 || die "Docker is not installed. Install Docker CE first:
  https://docs.docker.com/engine/install/ubuntu/
and complete the post-install steps:
  https://docs.docker.com/engine/install/linux-postinstall/"
    as_root docker info >/dev/null 2>&1 || die "Docker is installed but the daemon is not reachable. Start it with: sudo systemctl start docker"
    info "Docker $(as_root docker version --format '{{.Server.Version}}') is running"
}

check_kernel_modules() {
    if [[ "$SKIP_KERNEL_MODULES" == true ]]; then
        log "Skipping kernel module check (--skip-kernel-modules)"
        return 0
    fi
    log "Checking kernel modules: ${KERNEL_MODULES[*]}"
    local missing=()
    local module
    for module in "${KERNEL_MODULES[@]}"; do
        if [[ "$DRY_RUN" == true ]]; then
            grep -q "^${module} " /proc/modules || modinfo "$module" >/dev/null 2>&1 || missing+=("$module")
        else
            as_root modprobe "$module" 2>/dev/null || missing+=("$module")
        fi
    done
    if [[ ${#missing[@]} -eq 0 ]]; then
        info "All required kernel modules are available"
        return 0
    fi

    local builder="$REPO_DIR/.azure-pipelines/build_and_install_module.sh"
    if [[ "$DRY_RUN" == true ]]; then
        info "Missing: ${missing[*]}. Would build and install them with $builder"
        return 0
    fi
    [[ -x "$builder" ]] || die "Kernel modules missing (${missing[*]}) and $builder was not found."
    warn "Kernel modules not available: ${missing[*]}. They will be built from source for kernel $(uname -r)."
    confirm "Build and install the missing kernel modules now?"
    as_root "$builder"
}

install_bootstrap_packages() {
    local packages=(ca-certificates curl git python3 python3-yaml python3-requests)
    local missing=()
    local package
    for package in "${packages[@]}"; do
        [[ "$(dpkg-query -W -f='${Status}' "$package" 2>/dev/null || true)" == "install ok installed" ]] || missing+=("$package")
    done
    BOOTSTRAP_MISSING=("${missing[@]+"${missing[@]}"}")
    log "Checking setup tool prerequisites"
    if [[ ${#missing[@]} -eq 0 ]]; then
        info "Already installed: ${packages[*]}"
        return 0
    fi
    if [[ "$DRY_RUN" == true ]]; then
        info "Would install: ${missing[*]}"
        return 0
    fi
    as_root apt-get update
    as_root env DEBIAN_FRONTEND=noninteractive apt-get install -y "${missing[@]}"
}

fetch_swss_common() {
    if [[ "$DRY_RUN" == true ]]; then
        # Use a temporary user-owned checkout so a dry run changes nothing.
        local tmp_dir
        tmp_dir="$(mktemp -d)"
        CLEANUP_DIRS+=("$tmp_dir")
        SWSS_COMMON_CHECKOUT="$tmp_dir/sw-common"
        log "Fetching sonic-swss-common ($SWSS_COMMON_REF) into a temporary directory"
        git clone --quiet --depth 1 --branch "$SWSS_COMMON_REF" "$SWSS_COMMON_URL" "$SWSS_COMMON_CHECKOUT" \
            || die "Cannot clone $SWSS_COMMON_URL at '$SWSS_COMMON_REF'."
    else
        log "Fetching sonic-swss-common ($SWSS_COMMON_REF) into $SWSS_COMMON_DIR"
        local git_cmd=(as_root git -c "safe.directory=*")
        if [[ -e "$SWSS_COMMON_DIR" ]]; then
            local origin=""
            origin="$("${git_cmd[@]}" -C "$SWSS_COMMON_DIR" remote get-url origin 2>/dev/null || true)"
            if [[ "$origin" != *sonic-swss-common* ]]; then
                die "$SWSS_COMMON_DIR exists but is not a sonic-swss-common clone. Remove or rename it and re-run."
            fi
            if [[ -n "$("${git_cmd[@]}" -C "$SWSS_COMMON_DIR" status --porcelain --untracked-files=no)" ]]; then
                die "$SWSS_COMMON_DIR has local changes. Commit, stash or remove them and re-run."
            fi
            "${git_cmd[@]}" -C "$SWSS_COMMON_DIR" fetch --quiet --depth 1 origin "$SWSS_COMMON_REF" \
                || die "Cannot fetch '$SWSS_COMMON_REF' from $origin."
            "${git_cmd[@]}" -C "$SWSS_COMMON_DIR" checkout --quiet --detach FETCH_HEAD
        else
            "${git_cmd[@]}" clone --quiet --depth 1 --branch "$SWSS_COMMON_REF" "$SWSS_COMMON_URL" "$SWSS_COMMON_DIR" \
                || die "Cannot clone $SWSS_COMMON_URL at '$SWSS_COMMON_REF'."
        fi
    fi
    info "Using sonic-swss-common $(git -c "safe.directory=*" -C "$SWSS_COMMON_CHECKOUT" log -1 --format='%h %s')"

    [[ -d "$SWSS_COMMON_CHECKOUT/ci/buildenv_setup" ]] \
        || die "sonic-swss-common '$SWSS_COMMON_REF' has no ci/buildenv_setup. This script needs a branch that uses the shared CI setup tool (for example master)."
}

run_buildenv_setup() {
    [[ -f "$REPO_DIR/build-env/packages/test.yaml" ]] \
        || die "$REPO_DIR/build-env/packages/test.yaml not found. This sonic-swss branch predates the shared CI setup; follow the README of that branch instead."

    local args=(
        --repo-dir "$REPO_DIR"
        --scope test
        --arch "$SUPPORTED_ARCH"
        --debian-version "$ARTIFACT_DEBIAN_VERSION"
        --host-os "$HOST_OS"
        --branch "$BRANCH"
        --org-url "$AZP_ORG_URL"
    )

    log "Planned test-host setup (branch: $BRANCH)"
    PYTHONPATH="$SWSS_COMMON_CHECKOUT/ci" python3 -m buildenv_setup "${args[@]}" --dry-run

    if [[ "$DRY_RUN" == true ]]; then
        return 0
    fi
    confirm "Install the packages and artifacts listed above?"
    log "Installing test-host dependencies"
    PYTHONPATH="$SWSS_COMMON_CHECKOUT/ci" python3 -m buildenv_setup "${args[@]}"
}

verify_installation() {
    [[ "$DRY_RUN" == true ]] && return 0
    log "Verifying the installation"
    local package status failed=false
    for package in libyang3 libswsscommon python3-swsscommon; do
        status="$(dpkg-query -W -f='${Status} ${Version}' "$package" 2>/dev/null || true)"
        if [[ "$status" == "install ok installed "* ]]; then
            info "$package ${status#install ok installed }"
        else
            warn "$package is not fully installed (${status:-missing})"
            failed=true
        fi
    done
    # The tests run as root (sudo pytest), so check root's Python.
    if as_root python3 -c 'import pytest, flaky, docker, redis, libyang; from swsscommon import swsscommon' 2>/dev/null; then
        info "Python modules for root: pytest, flaky, docker, redis, libyang, swsscommon"
    else
        as_root python3 -c 'import pytest, flaky, docker, redis, libyang; from swsscommon import swsscommon' || true
        failed=true
    fi
    [[ "$failed" == false ]] || die "Verification failed; see the messages above."
}

apply_vs_image_fixes() {
    local image="$1"
    # docker-sonic-vs images built from sonic-buildimage between #30443 and
    # #30913 do not define BGPD_GRACEFUL_RESTART_ARG, so supervisord exits as
    # soon as the DVS container starts. Add the same default as #30913.
    local image_env
    image_env="$(as_root docker image inspect "$image" --format '{{range .Config.Env}}{{println .}}{{end}}')"
    if grep -q '^BGPD_GRACEFUL_RESTART_ARG=' <<<"$image_env"; then
        return 0
    fi
    if ! as_root docker run --rm --entrypoint grep "$image" -q 'ENV_BGPD_GRACEFUL_RESTART_ARG' \
            /etc/supervisor/conf.d/supervisord.conf 2>/dev/null; then
        return 0
    fi
    warn "$image lacks BGPD_GRACEFUL_RESTART_ARG and would exit at startup (fixed upstream in sonic-buildimage#30913). Adding the default to $image."
    printf 'FROM %s\nENV BGPD_GRACEFUL_RESTART_ARG=""\n' "$image" | as_root docker build --quiet -t "$image" - >/dev/null
}

setup_vs_image() {
    [[ "$DOWNLOAD_VS_IMAGE" == true || -n "$VS_IMAGE_FILE" ]] || return 0

    local image_file="$VS_IMAGE_FILE"
    local tmp_dir=""
    if [[ "$DOWNLOAD_VS_IMAGE" == true ]]; then
        local url="${VS_IMAGE_URL_BASE}?branchName=${BRANCH}&platform=vs&target=target/docker-sonic-vs.gz"
        log "Downloading docker-sonic-vs.gz for branch $BRANCH"
        info "$url"
        if [[ "$DRY_RUN" == true ]]; then
            info "Would download and load the image"
            [[ -z "$VS_TAG" ]] || info "Would tag it as $VS_TAG"
            return 0
        fi
        tmp_dir="$(mktemp -d /var/tmp/docker-sonic-vs.XXXXXX)"
        image_file="$tmp_dir/docker-sonic-vs.gz"
        curl -fL --retry 3 --progress-bar -o "$image_file" "$url" || { rm -rf "$tmp_dir"; die "Download failed: $url"; }
    else
        log "Loading docker-sonic-vs from $image_file"
        if [[ "$DRY_RUN" == true ]]; then
            info "Would load the image"
            [[ -z "$VS_TAG" ]] || info "Would tag it as $VS_TAG"
            return 0
        fi
    fi

    local load_output image
    load_output="$(as_root docker load -i "$image_file")"
    [[ -z "$tmp_dir" ]] || rm -rf "$tmp_dir"
    image="$(sed -n 's/^Loaded image: //p' <<<"$load_output" | tail -n 1)"
    [[ -n "$image" ]] || die "Could not determine the loaded image name from: $load_output"
    info "Loaded $image (docker load replaces any existing image with this name)"

    apply_vs_image_fixes "$image"

    LOADED_IMAGE="$image"
    if [[ -n "$VS_TAG" ]]; then
        as_root docker tag "$image" "$VS_TAG"
        LOADED_IMAGE="$VS_TAG"
        info "Tagged as $VS_TAG"
    fi
}

print_next_steps() {
    if [[ "$DRY_RUN" == true ]]; then
        log "Dry run complete; nothing was changed"
        return 0
    fi
    log "The host is ready for the DVS tests"
    local imgname=""
    if [[ -n "${LOADED_IMAGE:-}" && "$LOADED_IMAGE" != "docker-sonic-vs:latest" ]]; then
        imgname=" --imgname=$LOADED_IMAGE"
    fi
    if [[ -z "${LOADED_IMAGE:-}" ]]; then
        info "Load a docker-sonic-vs image if you have not already, for example:"
        info "  tests/$SCRIPT_NAME --download-vs-image"
    fi
    info "Run tests from the tests directory, for example:"
    info "  cd $REPO_DIR/tests"
    info "  sudo pytest -v test_copp.py$imgname"
}

main() {
    parse_args "$@"
    [[ "$DRY_RUN" == false ]] || log "Dry run: no changes will be made"
    check_os
    check_sudo
    check_docker
    check_kernel_modules
    install_bootstrap_packages
    if [[ "$DRY_RUN" == true && ${#BOOTSTRAP_MISSING[@]} -gt 0 ]]; then
        log "Dry run stops here: the package plan needs the prerequisites above, which are not installed yet"
        return 0
    fi
    fetch_swss_common
    run_buildenv_setup
    verify_installation
    setup_vs_image
    print_next_steps
}

main "$@"
