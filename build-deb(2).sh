#!/usr/bin/env bash
#
# build-deb.sh — compile, teste et empaquette libde265 en paquets .deb
#
# Cible principale : Orange Pi 6 Plus (SoC CIX CD8180, Cortex-A720/A520,
# ARMv9.2-A), Ubuntu 26.04 LTS aarch64. Fonctionne aussi sur toute
# distribution Debian/Ubuntu (amd64, arm64, armhf), en natif ou en croisé.
#
# Paquets produits (mêmes noms que les paquets officiels Debian/Ubuntu, pour
# remplacer proprement la version de la distribution sans casser les paquets
# qui en dépendent : libheif, gstreamer1.0-libde265, ...) :
#   libde265-0         bibliothèque partagée (libde265.so.0)
#   libde265-dev       en-têtes, lien .so, pkg-config, fichiers CMake
#   libde265-examples  outil en ligne de commande dec265
#
# Utilisation rapide (sur la carte) :
#   sudo apt install build-essential cmake dpkg-dev pkg-config
#   ./scripts/build-deb.sh
#   sudo apt install ./dist/libde265-0_*.deb ./dist/libde265-dev_*.deb ./dist/libde265-examples_*.deb
#
# Compilation croisée depuis un PC x86_64 :
#   sudo apt install g++-aarch64-linux-gnu qemu-user   # qemu : pour lancer les tests
#   ./scripts/build-deb.sh --arch arm64
#
# Toutes les options : ./scripts/build-deb.sh --help

set -Eeuo pipefail
umask 022                       # droits corrects dans les paquets (0644 / 0755)
export LC_ALL=C                 # sorties d'outils stables (parsing)

# --------------------------------------------------------------------------
# Valeurs par défaut
# --------------------------------------------------------------------------

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SRC_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"

ARCH=""                         # architecture Debian cible (défaut : native)
TUNE="auto"                     # -mtune AArch64 ; auto = cortex-a720 si supporté
CPU=""                          # -mcpu AArch64 (non portable, déconseillé pour un .deb)
REVISION="0trak1"               # révision Debian ajoutée à la version amont
MAINTAINER="${DEBFULLNAME:-libde265 local build} <${DEBEMAIL:-root@localhost}>"
OUT_DIR="${SRC_DIR}/dist"
WITH_SDL=0
RUN_TESTS=1
JOBS="$(nproc 2>/dev/null || echo 2)"
KEEP_BUILD=0

# --------------------------------------------------------------------------
# Fonctions utilitaires
# --------------------------------------------------------------------------

log()  { printf '\033[1;34m==>\033[0m %s\n' "$*"; }
warn() { printf '\033[1;33mATTENTION:\033[0m %s\n' "$*" >&2; }
die()  { printf '\033[1;31mERREUR:\033[0m %s\n' "$*" >&2; exit 1; }

usage() {
  cat <<EOF
Usage : $(basename "$0") [options]

  --arch ARCH          Architecture Debian cible (arm64, armhf, amd64...).
                       Défaut : architecture de la machine (dpkg --print-architecture).
  --tune CŒUR          AArch64 : valeur de -mtune (ordonnancement seulement,
                       binaire portable). 'auto' (défaut) = cortex-a720 si le
                       compilateur le connaît ; 'none' pour désactiver.
  --cpu CŒUR           AArch64 : valeur de -mcpu (ex. native). Peut utiliser des
                       instructions propres au processeur : le paquet risque de
                       planter (SIGILL) sur une autre carte. Déconseillé.
  --revision REV       Révision Debian (défaut : ${REVISION}).
  --maintainer "N <m>" Champ Maintainer (défaut : \$DEBFULLNAME <\$DEBEMAIL>).
  --output DIR         Dossier de sortie des .deb (défaut : ./dist).
  --with-sdl           Compiler dec265 avec l'affichage SDL2 (ajoute une dépendance).
  --skip-tests         Ne pas exécuter les tests (déconseillé).
  --jobs N             Compilation parallèle (défaut : ${JOBS}).
  --keep-build         Conserver les dossiers de compilation temporaires.
  -h, --help           Afficher cette aide.
EOF
}

need_value() { [[ $# -ge 2 && -n "$2" && "$2" != --* ]] || die "l'option $1 attend une valeur"; }

# Valide une valeur destinée à une option du compilateur ou à un champ de
# contrôle Debian : on refuse tout caractère qui pourrait être interprété.
check_token() {
  local name="$1" value="$2" re="$3"
  [[ "${value}" =~ ${re} ]] || die "valeur invalide pour ${name} : '${value}'"
}

# --------------------------------------------------------------------------
# Analyse des arguments
# --------------------------------------------------------------------------

while [[ $# -gt 0 ]]; do
  case "$1" in
    --arch)        need_value "$@"; ARCH="$2"; shift 2 ;;
    --tune)        need_value "$@"; TUNE="$2"; shift 2 ;;
    --cpu)         need_value "$@"; CPU="$2"; shift 2 ;;
    --revision)    need_value "$@"; REVISION="$2"; shift 2 ;;
    --maintainer)  need_value "$@"; MAINTAINER="$2"; shift 2 ;;
    --output)      need_value "$@"; OUT_DIR="$2"; shift 2 ;;
    --with-sdl)    WITH_SDL=1; shift ;;
    --skip-tests)  RUN_TESTS=0; shift ;;
    --jobs)        need_value "$@"; JOBS="$2"; shift 2 ;;
    --keep-build)  KEEP_BUILD=1; shift ;;
    -h|--help)     usage; exit 0 ;;
    *)             usage >&2; die "option inconnue : $1" ;;
  esac
done

check_token "--tune"     "${TUNE}"     '^[a-z0-9.+_-]+$'
[[ -z "${CPU}" ]] || check_token "--cpu" "${CPU}" '^[a-z0-9.+_-]+$'
check_token "--revision" "${REVISION}" '^[A-Za-z0-9.+~]+$'
check_token "--jobs"     "${JOBS}"     '^[1-9][0-9]*$'
[[ "${MAINTAINER}" != *$'\n'* ]] || die "--maintainer ne doit pas contenir de retour à la ligne"

[[ ${EUID} -ne 0 ]] || warn "inutile de lancer ce script en root (seul 'apt install' en a besoin)"

# --------------------------------------------------------------------------
# Prérequis et architecture
# --------------------------------------------------------------------------

for tool in cmake dpkg-deb dpkg-architecture dpkg-buildflags; do
  command -v "${tool}" >/dev/null 2>&1 || die "outil manquant : ${tool} (sudo apt install cmake dpkg-dev)"
done

BUILD_ARCH="$(dpkg --print-architecture)"
ARCH="${ARCH:-${BUILD_ARCH}}"
check_token "--arch" "${ARCH}" '^[a-z0-9]+$'

MULTIARCH="$(dpkg-architecture -a "${ARCH}" -q DEB_HOST_MULTIARCH 2>/dev/null)" \
  || die "architecture Debian inconnue : ${ARCH}"
GNU_TYPE="$(dpkg-architecture -a "${ARCH}" -q DEB_HOST_GNU_TYPE 2>/dev/null)"
GNU_CPU="$(dpkg-architecture -a "${ARCH}" -q DEB_HOST_GNU_CPU 2>/dev/null)"

CROSS=0
[[ "${ARCH}" == "${BUILD_ARCH}" ]] || CROSS=1

if [[ ${CROSS} -eq 1 ]]; then
  CC="${GNU_TYPE}-gcc"; CXX="${GNU_TYPE}-g++"; STRIP="${GNU_TYPE}-strip"
  command -v "${CXX}" >/dev/null 2>&1 || die "compilateur croisé absent : ${CXX} (sudo apt install g++-${GNU_TYPE})"
else
  CC="${CC:-gcc}"; CXX="${CXX:-g++}"; STRIP="strip"
  command -v "${CXX}" >/dev/null 2>&1 || die "compilateur C++ absent (sudo apt install build-essential)"
fi

# Exécution des binaires de test : natif, ou via qemu-user en croisé.
RUNNER=()
if [[ ${CROSS} -eq 1 && ${RUN_TESTS} -eq 1 ]]; then
  if command -v "qemu-${GNU_CPU}" >/dev/null 2>&1; then
    RUNNER=("qemu-${GNU_CPU}" -L "/usr/${GNU_TYPE}")
  else
    warn "qemu-${GNU_CPU} introuvable : les tests ne peuvent pas être exécutés en croisé (sudo apt install qemu-user)"
    RUN_TESTS=0
  fi
fi

# --------------------------------------------------------------------------
# Drapeaux de compilation
# --------------------------------------------------------------------------
#
# On reprend les drapeaux officiels de la distribution (dpkg-buildflags) avec
# tout le durcissement activé : -fstack-protector-strong, -fstack-clash-
# protection, _FORTIFY_SOURCE, RELRO + BIND_NOW, et sur arm64
# -mbranch-protection=standard (PAC + BTI, pris en charge par les cœurs
# ARMv9 du CD8180). CMAKE_BUILD_TYPE=Release ajoute ensuite -O3 -DNDEBUG.

export DEB_BUILD_MAINT_OPTIONS="hardening=+all"
export DEB_HOST_ARCH="${ARCH}"
CPPFLAGS_D="$(dpkg-buildflags --get CPPFLAGS)"
CFLAGS_D="$(dpkg-buildflags --get CFLAGS) ${CPPFLAGS_D}"
CXXFLAGS_D="$(dpkg-buildflags --get CXXFLAGS) ${CPPFLAGS_D}"
LDFLAGS_D="$(dpkg-buildflags --get LDFLAGS)"

ARCH_CMAKE_ARGS=()
if [[ "${ARCH}" == "arm64" ]]; then
  [[ "${TUNE}" == "auto" ]] && TUNE="cortex-a720"
  [[ "${TUNE}" == "none" ]] || ARCH_CMAKE_ARGS+=("-DDE265_ARM64_TUNE=${TUNE}")
  if [[ -n "${CPU}" ]]; then
    warn "--cpu ${CPU} : le paquet ne sera garanti que sur ce type de processeur"
    ARCH_CMAKE_ARGS+=("-DDE265_ARM64_CPU=${CPU}")
  fi
elif [[ -n "${CPU}" || ( "${TUNE}" != "auto" && "${TUNE}" != "none" ) ]]; then
  warn "--tune/--cpu ne concernent que arm64 : ignorés pour ${ARCH}"
fi

COMMON_CMAKE_ARGS=(
  -DCMAKE_BUILD_TYPE=Release
  -DCMAKE_INSTALL_PREFIX=/usr
  -DCMAKE_INSTALL_LIBDIR="lib/${MULTIARCH}"
  -DCMAKE_C_COMPILER="${CC}"
  -DCMAKE_CXX_COMPILER="${CXX}"
  -DCMAKE_C_FLAGS="${CFLAGS_D}"
  -DCMAKE_CXX_FLAGS="${CXXFLAGS_D}"
  -DCMAKE_EXE_LINKER_FLAGS="${LDFLAGS_D}"
  -DCMAKE_SHARED_LINKER_FLAGS="${LDFLAGS_D}"
  -DENABLE_SDL="$([[ ${WITH_SDL} -eq 1 ]] && echo ON || echo OFF)"
  -DENABLE_ENCODER=OFF
  "${ARCH_CMAKE_ARGS[@]}"
)

if [[ ${CROSS} -eq 1 ]]; then
  COMMON_CMAKE_ARGS+=(
    -DCMAKE_SYSTEM_NAME=Linux
    -DCMAKE_SYSTEM_PROCESSOR="${GNU_CPU}"
    -DCMAKE_FIND_ROOT_PATH="/usr/${GNU_TYPE}"
    -DCMAKE_FIND_ROOT_PATH_MODE_PROGRAM=NEVER
    -DCMAKE_FIND_ROOT_PATH_MODE_LIBRARY=ONLY
    -DCMAKE_FIND_ROOT_PATH_MODE_INCLUDE=ONLY
  )
fi

# --------------------------------------------------------------------------
# Dossiers de travail (temporaires, nettoyés à la sortie)
# --------------------------------------------------------------------------

WORK_DIR="$(mktemp -d "${TMPDIR:-/tmp}/libde265-deb.XXXXXXXX")"
cleanup() {
  if [[ ${KEEP_BUILD} -eq 1 ]]; then
    log "dossiers de compilation conservés dans ${WORK_DIR}"
  else
    rm -rf -- "${WORK_DIR}"
  fi
}
trap cleanup EXIT
trap 'die "échec à la ligne ${LINENO} : ${BASH_COMMAND}"' ERR

BUILD_PKG="${WORK_DIR}/build-pkg"     # compilation empaquetée (symboles masqués)
BUILD_TEST="${WORK_DIR}/build-test"   # compilation de test (outils internes)
STAGE="${WORK_DIR}/stage"             # installation DESTDIR complète
PKGROOT="${WORK_DIR}/pkgroot"         # arborescences des paquets

log "source : ${SRC_DIR}"
log "cible  : ${ARCH} (${MULTIARCH})$([[ ${CROSS} -eq 1 ]] && echo ', compilation croisée')"

# --------------------------------------------------------------------------
# 1. Compilation de la version empaquetée
# --------------------------------------------------------------------------

log "configuration (version empaquetée)"
cmake -S "${SRC_DIR}" -B "${BUILD_PKG}" "${COMMON_CMAKE_ARGS[@]}" >"${WORK_DIR}/cmake-pkg.log" \
  || { cat "${WORK_DIR}/cmake-pkg.log" >&2; die "échec de la configuration CMake"; }
grep -E "AArch64|SIMD|visibility" "${WORK_DIR}/cmake-pkg.log" || true

log "compilation (${JOBS} tâches)"
cmake --build "${BUILD_PKG}" --parallel "${JOBS}"

UPSTREAM_VERSION="$(sed -n 's/^CMAKE_PROJECT_VERSION:STATIC=//p' "${BUILD_PKG}/CMakeCache.txt")"
[[ "${UPSTREAM_VERSION}" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]] || die "version amont illisible : '${UPSTREAM_VERSION}'"
DEB_VERSION="${UPSTREAM_VERSION}-${REVISION}"
log "version du paquet : ${DEB_VERSION}"

# --------------------------------------------------------------------------
# 2. Tests (avant tout empaquetage : un échec arrête le script)
# --------------------------------------------------------------------------

if [[ ${RUN_TESTS} -eq 1 ]]; then
  # a) Tests unitaires : ils utilisent des symboles internes, d'où une seconde
  #    compilation avec les mêmes drapeaux mais tous les symboles exportés.
  log "compilation des tests unitaires"
  cmake -S "${SRC_DIR}" -B "${BUILD_TEST}" "${COMMON_CMAKE_ARGS[@]}" \
        -DENABLE_INTERNAL_DEVELOPMENT_TOOLS=ON >"${WORK_DIR}/cmake-test.log" \
    || { cat "${WORK_DIR}/cmake-test.log" >&2; die "échec de la configuration des tests"; }
  cmake --build "${BUILD_TEST}" --parallel "${JOBS}" --target tests

  log "tests unitaires (dont 'motion' : NEON contre référence scalaire)"
  LD_LIBRARY_PATH="${BUILD_TEST}/libde265" "${RUNNER[@]}" "${BUILD_TEST}/dev-tools/tests" \
    || die "les tests unitaires ont échoué"

  # b) Décodage réel avec la bibliothèque qui sera empaquetée, vérification du
  #    hash MD5 inscrit dans le flux (SEI), en mono puis multi-thread.
  log "décodage de testdata/girlshy.h265 avec vérification du hash SEI"
  for threads in 0 4; do
    LD_LIBRARY_PATH="${BUILD_PKG}/libde265" \
      "${RUNNER[@]}" "${BUILD_PKG}/dec265/dec265" -q -c -t "${threads}" "${SRC_DIR}/testdata/girlshy.h265" \
      || die "décodage de référence en échec (threads=${threads})"
  done
else
  warn "tests désactivés"
fi

# --------------------------------------------------------------------------
# 3. Installation dans un dossier temporaire et répartition en paquets
# --------------------------------------------------------------------------

log "installation dans le dossier temporaire"
DESTDIR="${STAGE}" cmake --install "${BUILD_PKG}" >/dev/null

LIBDIR="usr/lib/${MULTIARCH}"
[[ -f "${STAGE}/${LIBDIR}/pkgconfig/libde265.pc" ]] || die "installation incomplète (libde265.pc absent)"

# Déplace un chemin de STAGE vers l'arborescence d'un paquet.
take() {
  local pkg="$1" rel="$2"
  mkdir -p "${PKGROOT}/${pkg}/$(dirname "${rel}")"
  mv -- "${STAGE}/${rel}" "${PKGROOT}/${pkg}/${rel}"
}

PKG_LIB="libde265-0"
PKG_DEV="libde265-dev"
PKG_BIN="libde265-examples"

shopt -s nullglob
for f in "${STAGE}/${LIBDIR}"/libde265.so.*; do take "${PKG_LIB}" "${LIBDIR}/$(basename "${f}")"; done
take "${PKG_DEV}" "${LIBDIR}/libde265.so"
take "${PKG_DEV}" "${LIBDIR}/pkgconfig"
take "${PKG_DEV}" "${LIBDIR}/cmake"
take "${PKG_DEV}" "usr/include"
take "${PKG_BIN}" "usr/bin/dec265"
shopt -u nullglob

# Rien ne doit rester non attribué : sinon un fichier installé serait perdu.
leftover="$(find "${STAGE}" -type f -o -type l)"
[[ -z "${leftover}" ]] || die "fichiers installés non attribués à un paquet :"$'\n'"${leftover}"

# Suppression des symboles de débogage (taille divisée, comme dh_strip).
"${STRIP}" --strip-unneeded --remove-section=.comment --remove-section=.note \
  "${PKGROOT}/${PKG_LIB}/${LIBDIR}"/libde265.so.*.*.*
"${STRIP}" --remove-section=.comment --remove-section=.note "${PKGROOT}/${PKG_BIN}/usr/bin/dec265"

SONAME_FILE="$(cd "${PKGROOT}/${PKG_LIB}/${LIBDIR}" && ls libde265.so.*.*.*)"

# Contrôle informatif du durcissement arm64 : la note BTI n'est conservée par
# l'éditeur de liens que si TOUS les objets liés (y compris crti.o/crtn.o de la
# glibc) sont marqués. C'est le cas avec la glibc native d'Ubuntu récente ;
# pas toujours avec les glibc des chaînes croisées. La signature PAC des
# adresses de retour reste active dans le code dans tous les cas.
if [[ "${ARCH}" == "arm64" ]]; then
  READELF="$([[ ${CROSS} -eq 1 ]] && echo "${GNU_TYPE}-readelf" || echo readelf)"
  if command -v "${READELF}" >/dev/null 2>&1; then
    if "${READELF}" -n "${PKGROOT}/${PKG_LIB}/${LIBDIR}/${SONAME_FILE}" | grep -q "BTI"; then
      log "durcissement arm64 : note BTI/PAC présente dans ${SONAME_FILE}"
    else
      warn "note BTI absente de ${SONAME_FILE} (objets de démarrage de la glibc non marqués) ; PAC reste actif"
    fi
  fi
fi

# --------------------------------------------------------------------------
# 4. Dépendances (dpkg-shlibdeps si possible, sinon liste minimale sûre)
# --------------------------------------------------------------------------

# Le fichier shlibs de notre bibliothèque doit exister AVANT l'analyse de
# dec265 : avec -S, dpkg-shlibdeps résout libde265.so.0 vers NOTRE paquet
# (et non vers le libde265-0 de la distribution éventuellement installé).
mkdir -p "${PKGROOT}/${PKG_LIB}/DEBIAN"
echo "libde265 0 ${PKG_LIB} (>= ${UPSTREAM_VERSION})" >"${PKGROOT}/${PKG_LIB}/DEBIAN/shlibs"

compute_shlibdeps() {
  # $@ : fichiers ELF ; affiche la valeur de shlibs:Depends, ou rien en cas d'échec.
  local tmp="${WORK_DIR}/shlibdeps"
  mkdir -p "${tmp}/debian"
  printf 'Source: libde265\n\nPackage: %s\nArchitecture: any\n' "${PKG_LIB}" >"${tmp}/debian/control"
  ( cd "${tmp}" && dpkg-shlibdeps -O -S"${PKGROOT}/${PKG_LIB}" -l"${PKGROOT}/${PKG_LIB}/${LIBDIR}" "$@" 2>/dev/null ) \
    | sed -n 's/^shlibs:Depends=//p'
}

# Dépendances minimales sûres, utilisées si dpkg-shlibdeps échoue (cas typique :
# compilation croisée sans bibliothèques cibles enregistrées dans dpkg).
MIN_DEPS="libc6, libgcc-s1, libstdc++6"

DEPS_LIB="$(compute_shlibdeps "${PKGROOT}/${PKG_LIB}/${LIBDIR}/${SONAME_FILE}" || true)"
if [[ -z "${DEPS_LIB}" ]]; then
  warn "dpkg-shlibdeps indisponible pour ${ARCH} (${PKG_LIB}) : dépendances minimales utilisées"
  DEPS_LIB="${MIN_DEPS}"
fi

DEPS_BIN="$(compute_shlibdeps "${PKGROOT}/${PKG_BIN}/usr/bin/dec265" || true)"
if [[ -z "${DEPS_BIN}" ]]; then
  warn "dpkg-shlibdeps indisponible pour ${ARCH} (${PKG_BIN}) : dépendances minimales utilisées"
  DEPS_BIN="${MIN_DEPS}"
  [[ ${WITH_SDL} -eq 0 ]] || DEPS_BIN+=", libsdl2-2.0-0"
fi
# dec265 dépend de la bibliothèque de ce même build, pas d'une autre version.
DEPS_BIN="$(printf '%s' "${DEPS_BIN}" | sed -E 's/(^|, )libde265-0( \([^)]*\))?//g; s/^, //')"
DEPS_BIN="${PKG_LIB} (= ${DEB_VERSION})${DEPS_BIN:+, ${DEPS_BIN}}"

# --------------------------------------------------------------------------
# 5. Métadonnées Debian et construction des .deb
# --------------------------------------------------------------------------

HOMEPAGE="https://github.com/Trak-unixbased/libde265"

write_copyright() {
  local pkg="$1" license="$2"
  local doc="${PKGROOT}/${pkg}/usr/share/doc/${pkg}"
  mkdir -p "${doc}"
  {
    echo "Format: https://www.debian.org/doc/packaging-manuals/copyright-format/1.0/"
    echo "Upstream-Name: libde265"
    echo "Source: ${HOMEPAGE}"
    echo
    echo "Files: *"
    echo "Copyright: 2013-2026 struktur AG, Dirk Farin and the libde265 contributors"
    echo "License: ${license}"
    echo
    cat "${SRC_DIR}/COPYING"
  } >"${doc}/copyright"
  # Journal des modifications Debian minimal (attendu dans un paquet binaire).
  {
    echo "libde265 (${DEB_VERSION}) unstable; urgency=medium"
    echo
    echo "  * Build local : NEON AArch64, compilation pour ${ARCH}."
    echo
    echo " -- ${MAINTAINER}  $(date -R)"
  } | gzip -9n >"${doc}/changelog.Debian.gz"
}

write_control() {
  local pkg="$1" section="$2" depends="$3" short="$4" long="$5" extra="${6:-}"
  local root="${PKGROOT}/${pkg}"
  mkdir -p "${root}/DEBIAN"
  local size
  size="$(du -sk --exclude=DEBIAN "${root}" | cut -f1)"
  {
    echo "Package: ${pkg}"
    echo "Source: libde265"
    echo "Version: ${DEB_VERSION}"
    echo "Architecture: ${ARCH}"
    echo "Maintainer: ${MAINTAINER}"
    echo "Installed-Size: ${size}"
    echo "Depends: ${depends}"
    [[ -z "${extra}" ]] || printf '%s\n' "${extra}"
    echo "Section: ${section}"
    echo "Priority: optional"
    echo "Homepage: ${HOMEPAGE}"
    echo "Description: ${short}"
    printf '%s\n' "${long}" | sed 's/^/ /'
  } >"${root}/DEBIAN/control"
}

write_md5sums() {
  local root="${PKGROOT}/$1"
  ( cd "${root}" && find . -path ./DEBIAN -prune -o -type f -print0 | LC_ALL=C sort -z \
      | xargs -0 md5sum | sed 's#  \./#  #' ) >"${root}/DEBIAN/md5sums"
}

# --- libde265-0 ---
write_copyright "${PKG_LIB}" "LGPL-3+"
write_control "${PKG_LIB}" "libs" "${DEPS_LIB}" \
  "Open H.265 video codec implementation" \
"libde265 is an open source implementation of the H.265 video codec.
This build includes NEON (AArch64) acceleration of motion compensation.
.
This package contains the shared library." \
"Multi-Arch: same"
echo "activate-noawait ldconfig" >"${PKGROOT}/${PKG_LIB}/DEBIAN/triggers"
write_md5sums "${PKG_LIB}"

# --- libde265-dev ---
write_copyright "${PKG_DEV}" "LGPL-3+"
write_control "${PKG_DEV}" "libdevel" "${PKG_LIB} (= ${DEB_VERSION})" \
  "Open H.265 video codec implementation - development files" \
"libde265 is an open source implementation of the H.265 video codec.
.
This package contains the headers, pkg-config and CMake files." \
"Multi-Arch: same"
write_md5sums "${PKG_DEV}"

# --- libde265-examples ---
write_copyright "${PKG_BIN}" "MIT"
write_control "${PKG_BIN}" "video" "${DEPS_BIN}" \
  "Open H.265 video codec implementation - examples" \
"libde265 is an open source implementation of the H.265 video codec.
.
This package contains dec265, a command line H.265 decoder
(raw .h265/.hevc streams to YUV, with optional hash verification)."
write_md5sums "${PKG_BIN}"

mkdir -p "${OUT_DIR}"
for pkg in "${PKG_LIB}" "${PKG_DEV}" "${PKG_BIN}"; do
  # Droits normalisés (fichiers 0644, exécutables et dossiers 0755).
  find "${PKGROOT}/${pkg}" -type d -exec chmod 0755 {} +
  find "${PKGROOT}/${pkg}" -type f -exec chmod 0644 {} +
  [[ "${pkg}" != "${PKG_BIN}" ]] || chmod 0755 "${PKGROOT}/${pkg}/usr/bin/dec265"

  deb="${OUT_DIR}/${pkg}_${DEB_VERSION}_${ARCH}.deb"
  dpkg-deb --root-owner-group -Zxz --build "${PKGROOT}/${pkg}" "${deb}" >/dev/null
  log "paquet créé : ${deb}"
done

# --------------------------------------------------------------------------
# 6. Résumé
# --------------------------------------------------------------------------

echo
log "terminé. Installation :"
echo "  sudo apt install ${OUT_DIR}/${PKG_LIB}_${DEB_VERSION}_${ARCH}.deb \\"
echo "                   ${OUT_DIR}/${PKG_DEV}_${DEB_VERSION}_${ARCH}.deb \\"
echo "                   ${OUT_DIR}/${PKG_BIN}_${DEB_VERSION}_${ARCH}.deb"
echo
echo "Vérification après installation :"
echo "  dec265 -q -c ${SRC_DIR}/testdata/girlshy.h265 && echo OK"
echo "  pkg-config --modversion libde265"
