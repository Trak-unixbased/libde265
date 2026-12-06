/*
 * H.265 video codec.
 * Copyright (c) 2013-2014 struktur AG, Dirk Farin <farin@struktur.de>
 *
 * This file is part of libde265.
 *
 * libde265 is free software: you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as
 * published by the Free Software Foundation, either version 3 of
 * the License, or (at your option) any later version.
 *
 * libde265 is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public License
 * along with libde265.  If not, see <http://www.gnu.org/licenses/>.
 */

/*
 * Compensation de mouvement en NEON AArch64 (intrinsèques ACLE).
 *
 * ------------------------------------------------------------------------
 * Principes de conception (communs à tout le fichier)
 * ------------------------------------------------------------------------
 *
 * 1. Bit-exactitude.
 *    Chaque noyau produit exactement le même résultat que sa référence de
 *    fallback-motion.cc, y compris sur des données « impossibles » (pixels
 *    hors plage dans une image corrompue). C'est vérifié de façon exhaustive
 *    (toutes tailles, toutes fractions, données aléatoires) par
 *    dev-tools/test-motion.cc. Les astuces arithmétiques utilisées sont
 *    justifiées à l'endroit où elles apparaissent.
 *
 * 2. Aucune lecture hors zone.
 *    Les implémentations SIMD classiques lisent 16 octets d'un coup et
 *    débordent de quelques octets au-delà du bloc utile. Ici, chaque
 *    chargement ne couvre QUE des échantillons que la version scalaire lit
 *    aussi : blocs de 8, puis un bloc de 4 (chargement 32 bits exact), puis
 *    reste scalaire. Coût : quelques chargements de plus (les cœurs
 *    Cortex-A720 du CIX CD8180 ont 3 ports de chargement, c'est négligeable),
 *    gain : aucune dépendance au remplissage (MEMORY_PADDING) des plans
 *    image, y compris pour les allocateurs d'images fournis par l'application.
 *
 * 3. Tampons bornés.
 *    Les blocs de prédiction font au plus 64x64 (MAX_CU_SIZE). Le tampon
 *    intermédiaire est alloué sur la pile avec cette taille maximale ; toute
 *    taille supérieure (impossible avec un flux conforme, mais on reste
 *    défensif) est renvoyée vers l'implémentation scalaire au lieu de
 *    déborder.
 *
 * 4. Lisibilité.
 *    Les coefficients des filtres sont des constantes de compilation
 *    (templates) : le compilateur déroule les boucles de taps et choisit
 *    directement umlal/umlsl. Aucun assembleur à maintenir.
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include "neon-motion.h"
#include "fallback-motion.h"
#include "util.h"

#include <arm_neon.h>
#include <string.h>
#include <algorithm>


// Déroulage complet des petites boucles de taps (7 ou 8 itérations).
#if defined(__clang__)
#define DE265_UNROLL _Pragma("unroll")
#elif defined(__GNUC__)
#define DE265_UNROLL _Pragma("GCC unroll 8")
#else
#define DE265_UNROLL
#endif


namespace {

// Taille maximale d'un bloc de prédiction (MAX_CU_SIZE dans motion.cc).
constexpr int kMaxPb = 64;
// Tampon intermédiaire H→V : 64 colonnes, 64 lignes + 7 lignes de contexte
// pour le filtre vertical 8 taps.
constexpr int kTmpStride = kMaxPb;
constexpr int kTmpRows   = kMaxPb + 7;


// ------------------------------------------------------------------------
// Coefficients des filtres d'interpolation (spec. tableaux 8-11 et 8-12)
// ------------------------------------------------------------------------

// Filtre luma : 'start' est la position du premier tap par rapport à
// l'échantillon de sortie, 'n' le nombre de taps non nuls. On ne lit ainsi
// que les échantillons réellement utilisés (cf. extra_before/extra_after de
// fallback-motion.cc : 3/3, 3/4, 2/4).
struct QpelTaps { int start; int n; int c[8]; };

constexpr QpelTaps kQpel[4] = {
  {  0, 1, {  1,  0,   0,  0,   0,   0,  0,  0 } },  // fraction 0 : copie (non filtrée)
  { -3, 7, { -1,  4, -10, 58,  17,  -5,  1,  0 } },  // 1/4
  { -3, 8, { -1,  4, -11, 40,  40, -11,  4, -1 } },  // 1/2
  { -2, 7, {  1, -5,  17, 58, -10,   4, -1,  0 } },  // 3/4
};

// Filtre chroma 4 taps, premier tap à -1. Pour toutes les fractions 1..7,
// le signe des coefficients est (-, +, +, -) : on exploite cette propriété
// pour travailler en arithmétique non signée (voir epel_u8/epel_u16).
constexpr int kEpelStart = -1;
constexpr int kEpel[8][4] = {
  {  0, 64,  0,  0 },
  { -2, 58, 10, -2 },
  { -4, 54, 16, -2 },
  { -6, 46, 28, -4 },
  { -4, 36, 36, -4 },
  { -4, 28, 46, -6 },
  { -2, 16, 54, -4 },
  { -2, 10, 58, -2 },
};


// ------------------------------------------------------------------------
// Utilitaires de chargement / stockage exacts
// ------------------------------------------------------------------------

// Charge exactement 4 octets (pas de sur-lecture), dupliqués dans les deux
// moitiés du vecteur. memcpy est compilé en un unique 'ldr s' ; il évite toute
// hypothèse d'alignement sur le pointeur.
inline uint8x8_t load4_u8(const uint8_t* p)
{
  uint32_t v;
  memcpy(&v, p, 4);
  return vreinterpret_u8_u32(vdup_n_u32(v));
}

// Stocke exactement 4 octets (voie basse du vecteur).
inline void store4_u8(uint8_t* p, uint8x8_t v)
{
  const uint32_t w = vget_lane_u32(vreinterpret_u32_u8(v), 0);
  memcpy(p, &w, 4);
}

// Parcours d'une ligne de 'w' échantillons : blocs de 8, puis au plus un bloc
// de 4, puis le reste (largeurs chroma 2, 6, 12, 24...) en scalaire.
// Les lambdas sont intégrées par le compilateur (aucun appel indirect).
template <class F8, class F4, class F1>
inline void for_each_chunk(int w, F8&& f8, F4&& f4, F1&& f1)
{
  int x = 0;
  for (; x + 8 <= w; x += 8) f8(x);
  for (; x + 4 <= w; x += 4) f4(x);
  for (; x < w; x++)         f1(x);
}


// ------------------------------------------------------------------------
// Filtres élémentaires
// ------------------------------------------------------------------------

// Somme pondérée luma sur des pixels 8 bits, sans décalage.
//
// Astuce : on multiplie des octets non signés par |coefficient| avec
// umlal/umlsl (accumulateur 16 bits non signé, arithmétique modulo 2^16).
// Le résultat exact tient dans [-6120, 22440] ⊂ int16 ; l'arithmétique
// modulaire donne donc, une fois réinterprétée en int16, exactement la
// valeur que calcule la version scalaire en 'int'. C'est la technique la plus
// économique (une seule instruction par tap pour 8 pixels).
template <int F, bool FOUR>
inline int16x8_t qpel_u8(const uint8_t* first, ptrdiff_t step)
{
  constexpr QpelTaps T = kQpel[F];
  uint16x8_t acc = vdupq_n_u16(0);

  DE265_UNROLL
  for (int k = 0; k < T.n; k++) {
    const uint8_t* q = first + k * step;
    const uint8x8_t v = FOUR ? load4_u8(q) : vld1_u8(q);
    const int c = T.c[k];
    if (c > 0) acc = vmlal_u8(acc, v, vdup_n_u8(static_cast<uint8_t>(c)));
    else       acc = vmlsl_u8(acc, v, vdup_n_u8(static_cast<uint8_t>(-c)));
  }
  return vreinterpretq_s16_u16(acc);
}

// Somme pondérée luma sur des pixels 9..16 bits, puis décalage arithmétique
// à droite de 'shift' (passé sous forme de vecteur -shift pour sshl).
//
// Même astuce modulaire, en 32 bits : |somme| <= 88 * 65535 < 2^31, donc la
// réinterprétation en int32 est exacte même pour des pixels hors plage
// (image corrompue). La conversion finale int32 -> int16 par xtn tronque comme
// la conversion implicite de la version scalaire.
template <int F, bool FOUR>
inline int16x8_t qpel_u16(const uint16_t* first, ptrdiff_t step, int32x4_t nshift)
{
  constexpr QpelTaps T = kQpel[F];
  uint32x4_t lo = vdupq_n_u32(0);
  uint32x4_t hi = vdupq_n_u32(0);

  DE265_UNROLL
  for (int k = 0; k < T.n; k++) {
    const uint16_t* q = first + k * step;
    const int c = T.c[k];
    const uint16_t a = static_cast<uint16_t>(c > 0 ? c : -c);
    if (FOUR) {
      const uint16x4_t v = vld1_u16(q);
      lo = (c > 0) ? vmlal_n_u16(lo, v, a) : vmlsl_n_u16(lo, v, a);
    }
    else {
      const uint16x8_t v = vld1q_u16(q);
      lo = (c > 0) ? vmlal_n_u16(lo, vget_low_u16(v), a) : vmlsl_n_u16(lo, vget_low_u16(v), a);
      hi = (c > 0) ? vmlal_high_n_u16(hi, v, a)          : vmlsl_high_n_u16(hi, v, a);
    }
  }

  const int16x4_t rlo = vmovn_s32(vshlq_s32(vreinterpretq_s32_u32(lo), nshift));
  if (FOUR) return vcombine_s16(rlo, vdup_n_s16(0));
  const int16x4_t rhi = vmovn_s32(vshlq_s32(vreinterpretq_s32_u32(hi), nshift));
  return vcombine_s16(rlo, rhi);
}

// Filtre vertical luma sur le tampon intermédiaire (int16 signé), avec
// accumulation 32 bits (smlal) puis décalage arithmétique.
template <int F, bool FOUR>
inline int16x8_t qpel_s16(const int16_t* first, ptrdiff_t step, int32x4_t nshift)
{
  constexpr QpelTaps T = kQpel[F];
  int32x4_t lo = vdupq_n_s32(0);
  int32x4_t hi = vdupq_n_s32(0);

  DE265_UNROLL
  for (int k = 0; k < T.n; k++) {
    const int16_t* q = first + k * step;
    const int16_t c = static_cast<int16_t>(T.c[k]);
    if (FOUR) {
      lo = vmlal_n_s16(lo, vld1_s16(q), c);
    }
    else {
      const int16x8_t v = vld1q_s16(q);
      lo = vmlal_n_s16(lo, vget_low_s16(v), c);
      hi = vmlal_high_n_s16(hi, v, c);
    }
  }

  const int16x4_t rlo = vmovn_s32(vshlq_s32(lo, nshift));
  if (FOUR) return vcombine_s16(rlo, vdup_n_s16(0));
  return vcombine_s16(rlo, vmovn_s32(vshlq_s32(hi, nshift)));
}

// Versions scalaires (restes de ligne) : même formule que fallback-motion.cc.
template <int F, class T>
inline int qpel_scalar(const T* first, ptrdiff_t step)
{
  int s = 0;
  for (int k = 0; k < kQpel[F].n; k++) {
    s += kQpel[F].c[k] * first[k * step];
  }
  return s;
}


// Coefficients chroma préparés pour un appel (fraction connue à l'exécution).
struct EpelCoef
{
  int c[4];        // coefficients signés (pour le scalaire et le filtre int16)
  uint16_t a[4];   // valeurs absolues (pour les filtres non signés)
};

inline EpelCoef make_epel_coef(int frac)
{
  EpelCoef e;
  for (int k = 0; k < 4; k++) {
    e.c[k] = kEpel[frac][k];
    e.a[k] = static_cast<uint16_t>(kEpel[frac][k] < 0 ? -kEpel[frac][k] : kEpel[frac][k]);
  }
  return e;
}

// Filtre chroma sur pixels 8 bits, sans décalage. Signes fixes (-,+,+,-) :
//   acc = b*p1 + c*p2 - a*p0 - d*p3   (modulo 2^16, exact, cf. qpel_u8)
template <bool FOUR>
inline int16x8_t epel_u8(const uint8_t* first, ptrdiff_t step, const EpelCoef& e)
{
  const uint8x8_t p0 = FOUR ? load4_u8(first)            : vld1_u8(first);
  const uint8x8_t p1 = FOUR ? load4_u8(first + step)     : vld1_u8(first + step);
  const uint8x8_t p2 = FOUR ? load4_u8(first + 2 * step) : vld1_u8(first + 2 * step);
  const uint8x8_t p3 = FOUR ? load4_u8(first + 3 * step) : vld1_u8(first + 3 * step);

  uint16x8_t acc = vmull_u8(p1, vdup_n_u8(static_cast<uint8_t>(e.a[1])));
  acc = vmlal_u8(acc, p2, vdup_n_u8(static_cast<uint8_t>(e.a[2])));
  acc = vmlsl_u8(acc, p0, vdup_n_u8(static_cast<uint8_t>(e.a[0])));
  acc = vmlsl_u8(acc, p3, vdup_n_u8(static_cast<uint8_t>(e.a[3])));
  return vreinterpretq_s16_u16(acc);
}

// Filtre chroma sur pixels 9..16 bits (non signés), accumulation 32 bits
// modulaire puis décalage arithmétique.
template <bool FOUR>
inline int16x8_t epel_u16(const uint16_t* first, ptrdiff_t step, const EpelCoef& e,
                          int32x4_t nshift)
{
  uint32x4_t lo = vdupq_n_u32(0);
  uint32x4_t hi = vdupq_n_u32(0);

  DE265_UNROLL
  for (int k = 0; k < 4; k++) {
    const uint16_t* q = first + k * step;
    const bool pos = (k == 1 || k == 2);
    if (FOUR) {
      const uint16x4_t v = vld1_u16(q);
      lo = pos ? vmlal_n_u16(lo, v, e.a[k]) : vmlsl_n_u16(lo, v, e.a[k]);
    }
    else {
      const uint16x8_t v = vld1q_u16(q);
      lo = pos ? vmlal_n_u16(lo, vget_low_u16(v), e.a[k]) : vmlsl_n_u16(lo, vget_low_u16(v), e.a[k]);
      hi = pos ? vmlal_high_n_u16(hi, v, e.a[k])          : vmlsl_high_n_u16(hi, v, e.a[k]);
    }
  }

  const int16x4_t rlo = vmovn_s32(vshlq_s32(vreinterpretq_s32_u32(lo), nshift));
  if (FOUR) return vcombine_s16(rlo, vdup_n_s16(0));
  return vcombine_s16(rlo, vmovn_s32(vshlq_s32(vreinterpretq_s32_u32(hi), nshift)));
}

// Filtre chroma vertical sur le tampon intermédiaire int16 signé.
template <bool FOUR>
inline int16x8_t epel_s16(const int16_t* first, ptrdiff_t step, const EpelCoef& e,
                          int32x4_t nshift)
{
  int32x4_t lo = vdupq_n_s32(0);
  int32x4_t hi = vdupq_n_s32(0);

  DE265_UNROLL
  for (int k = 0; k < 4; k++) {
    const int16_t* q = first + k * step;
    const int16_t c = static_cast<int16_t>(e.c[k]);
    if (FOUR) {
      lo = vmlal_n_s16(lo, vld1_s16(q), c);
    }
    else {
      const int16x8_t v = vld1q_s16(q);
      lo = vmlal_n_s16(lo, vget_low_s16(v), c);
      hi = vmlal_high_n_s16(hi, v, c);
    }
  }

  const int16x4_t rlo = vmovn_s32(vshlq_s32(lo, nshift));
  if (FOUR) return vcombine_s16(rlo, vdup_n_s16(0));
  return vcombine_s16(rlo, vmovn_s32(vshlq_s32(hi, nshift)));
}

template <class T>
inline int epel_scalar(const T* first, ptrdiff_t step, const EpelCoef& e)
{
  return e.c[0] * first[0] + e.c[1] * first[step] + e.c[2] * first[2 * step] + e.c[3] * first[3 * step];
}


// Raccourcis de stockage d'un résultat int16 (8 ou 4 valeurs).
inline void st8(int16_t* p, int16x8_t v) { vst1q_s16(p, v); }
inline void st4(int16_t* p, int16x8_t v) { vst1_s16(p, vget_low_s16(v)); }


// ========================================================================
// Copies plein-pixel
// ========================================================================

// out = pixel << 6 (8 bits). ushll élargit et décale en une instruction.
void copy_shift6_8(int16_t* out, ptrdiff_t out_stride,
                   const uint8_t* src, ptrdiff_t src_stride, int w, int h)
{
  for (int y = 0; y < h; y++) {
    const uint8_t* s = src + y * src_stride;
    int16_t* o = out + y * out_stride;

    for_each_chunk(w,
      [&](int x) { st8(o + x, vreinterpretq_s16_u16(vshll_n_u8(vld1_u8(s + x), 6))); },
      [&](int x) { st4(o + x, vreinterpretq_s16_u16(vshll_n_u8(load4_u8(s + x), 6))); },
      [&](int x) { o[x] = static_cast<int16_t>(s[x] << 6); });
  }
}

// out = pixel << shift3 (9..16 bits). Le décalage se fait modulo 2^16 comme
// la conversion int -> int16_t de la version scalaire.
void copy_shift_16(int16_t* out, ptrdiff_t out_stride,
                   const uint16_t* src, ptrdiff_t src_stride, int w, int h, int shift)
{
  const int16x8_t vs = vdupq_n_s16(static_cast<int16_t>(shift));

  for (int y = 0; y < h; y++) {
    const uint16_t* s = src + y * src_stride;
    int16_t* o = out + y * out_stride;

    for_each_chunk(w,
      [&](int x) { st8(o + x, vreinterpretq_s16_u16(vshlq_u16(vld1q_u16(s + x), vs))); },
      [&](int x) { vst1_s16(o + x, vreinterpret_s16_u16(vshl_u16(vld1_u16(s + x), vget_low_s16(vs)))); },
      [&](int x) { o[x] = static_cast<int16_t>(s[x] << shift); });
  }
}


// ========================================================================
// Interpolation luma (qpel), 8 bits
// ========================================================================

typedef void (*qpel8_fn)(int16_t*, ptrdiff_t, const uint8_t*, ptrdiff_t, int, int, int16_t*);

// Table des références scalaires, utilisée pour les tailles hors limites.
const qpel8_fn kQpel8Fallback[4][4] = {
  { put_qpel_0_0_fallback, put_qpel_0_1_fallback, put_qpel_0_2_fallback, put_qpel_0_3_fallback },
  { put_qpel_1_0_fallback, put_qpel_1_1_fallback, put_qpel_1_2_fallback, put_qpel_1_3_fallback },
  { put_qpel_2_0_fallback, put_qpel_2_1_fallback, put_qpel_2_2_fallback, put_qpel_2_3_fallback },
  { put_qpel_3_0_fallback, put_qpel_3_1_fallback, put_qpel_3_2_fallback, put_qpel_3_3_fallback },
};

// Ligne filtrée horizontalement (8 bits, sans décalage : shift1 = 0).
template <int XF>
inline void qpel8_h_row(int16_t* o, const uint8_t* s, int w)
{
  const uint8_t* f = s + kQpel[XF].start;
  for_each_chunk(w,
    [&](int x) { st8(o + x, qpel_u8<XF, false>(f + x, 1)); },
    [&](int x) { st4(o + x, qpel_u8<XF, true >(f + x, 1)); },
    [&](int x) { o[x] = static_cast<int16_t>(qpel_scalar<XF>(f + x, 1)); });
}

template <int XF, int YF>
void put_qpel_8_neon(int16_t* out, ptrdiff_t out_stride,
                     const uint8_t* src, ptrdiff_t src_stride,
                     int w, int h, int16_t* mcbuffer)
{
  if (w > kMaxPb || h > kMaxPb) {
    kQpel8Fallback[XF][YF](out, out_stride, src, src_stride, w, h, mcbuffer);
    return;
  }

  if constexpr (XF == 0 && YF == 0) {
    copy_shift6_8(out, out_stride, src, src_stride, w, h);
  }
  else if constexpr (YF == 0) {
    // Filtre horizontal seul : sortie = somme brute (shift1 = 0 en 8 bits).
    for (int y = 0; y < h; y++) {
      qpel8_h_row<XF>(out + y * out_stride, src + y * src_stride, w);
    }
  }
  else if constexpr (XF == 0) {
    // Filtre vertical seul, directement sur les pixels (vshift = shift1 = 0).
    for (int y = 0; y < h; y++) {
      const uint8_t* f = src + (y + kQpel[YF].start) * src_stride;
      int16_t* o = out + y * out_stride;
      for_each_chunk(w,
        [&](int x) { st8(o + x, qpel_u8<YF, false>(f + x, src_stride)); },
        [&](int x) { st4(o + x, qpel_u8<YF, true >(f + x, src_stride)); },
        [&](int x) { o[x] = static_cast<int16_t>(qpel_scalar<YF>(f + x, src_stride)); });
    }
  }
  else {
    // Séparable : horizontal vers un tampon int16, puis vertical >> 6.
    // Le tampon est en ordre ligne (et non transposé comme dans la version
    // scalaire) pour que les deux passes fassent des accès contigus.
    alignas(16) int16_t tmp[kTmpRows * kTmpStride];
    const int rows = h + kQpel[YF].n - 1;
    const uint8_t* s0 = src + kQpel[YF].start * src_stride;

    for (int r = 0; r < rows; r++) {
      qpel8_h_row<XF>(tmp + r * kTmpStride, s0 + r * src_stride, w);
    }

    const int32x4_t ns = vdupq_n_s32(-6);
    for (int y = 0; y < h; y++) {
      const int16_t* f = tmp + y * kTmpStride;
      int16_t* o = out + y * out_stride;
      for_each_chunk(w,
        [&](int x) { st8(o + x, qpel_s16<YF, false>(f + x, kTmpStride, ns)); },
        [&](int x) { st4(o + x, qpel_s16<YF, true >(f + x, kTmpStride, ns)); },
        [&](int x) { o[x] = static_cast<int16_t>(qpel_scalar<YF>(f + x, kTmpStride) >> 6); });
    }
  }
}


// ========================================================================
// Interpolation luma (qpel), 9..12 bits (intermédiaires int16)
// ========================================================================

typedef void (*qpel16_fn)(int16_t*, ptrdiff_t, const uint16_t*, ptrdiff_t, int, int, int16_t*, int);

void put_qpel_0_0_16_fb(int16_t* o, ptrdiff_t os, const uint16_t* s, ptrdiff_t ss,
                        int w, int h, int16_t* mc, int bd)
{
  put_qpel_0_0_fallback_16<int16_t>(o, os, s, ss, w, h, mc, bd);
}

const qpel16_fn kQpel16Fallback[4][4] = {
  { put_qpel_0_0_16_fb,       put_qpel_0_1_fallback_16, put_qpel_0_2_fallback_16, put_qpel_0_3_fallback_16 },
  { put_qpel_1_0_fallback_16, put_qpel_1_1_fallback_16, put_qpel_1_2_fallback_16, put_qpel_1_3_fallback_16 },
  { put_qpel_2_0_fallback_16, put_qpel_2_1_fallback_16, put_qpel_2_2_fallback_16, put_qpel_2_3_fallback_16 },
  { put_qpel_3_0_fallback_16, put_qpel_3_1_fallback_16, put_qpel_3_2_fallback_16, put_qpel_3_3_fallback_16 },
};

template <int XF>
inline void qpel16_h_row(int16_t* o, const uint16_t* s, int w, int shift, int32x4_t ns)
{
  const uint16_t* f = s + kQpel[XF].start;
  for_each_chunk(w,
    [&](int x) { st8(o + x, qpel_u16<XF, false>(f + x, 1, ns)); },
    [&](int x) { st4(o + x, qpel_u16<XF, true >(f + x, 1, ns)); },
    [&](int x) { o[x] = static_cast<int16_t>(qpel_scalar<XF>(f + x, 1) >> shift); });
}

template <int XF, int YF>
void put_qpel_16_neon(int16_t* out, ptrdiff_t out_stride,
                      const uint16_t* src, ptrdiff_t src_stride,
                      int w, int h, int16_t* mcbuffer, int bit_depth)
{
  // Ce chemin n'est valable qu'avec des intermédiaires int16 (BitDepth <= 12).
  if (w > kMaxPb || h > kMaxPb || bit_depth < 9 || bit_depth > MC_MAX_BIT_DEPTH_INT16) {
    kQpel16Fallback[XF][YF](out, out_stride, src, src_stride, w, h, mcbuffer, bit_depth);
    return;
  }

  // shift1 = Min(4, BitDepth - 8) ; shift3 = Max(2, 14 - BitDepth) (spec 8.5.3.3.3.2)
  const int shift1 = std::min(4, bit_depth - 8);
  const int32x4_t ns1 = vdupq_n_s32(-shift1);

  if constexpr (XF == 0 && YF == 0) {
    copy_shift_16(out, out_stride, src, src_stride, w, h, std::max(2, 14 - bit_depth));
  }
  else if constexpr (YF == 0) {
    for (int y = 0; y < h; y++) {
      qpel16_h_row<XF>(out + y * out_stride, src + y * src_stride, w, shift1, ns1);
    }
  }
  else if constexpr (XF == 0) {
    // Vertical seul sur pixels : vshift = shift1.
    //
    // Subtilité de bit-exactitude : pour xFrac == 0, la référence recopie
    // d'abord les pixels dans son tampon intermédiaire int16_t (*o = *p), puis
    // filtre ce tampon. Un pixel > 32767 (image corrompue) y devient négatif.
    // On reproduit cela en lisant les pixels comme int16 signés (aliasing
    // uint16_t/int16_t autorisé par le standard) et en utilisant le filtre
    // signé. Pour des pixels valides (<= 4095), le résultat est identique.
    for (int y = 0; y < h; y++) {
      const int16_t* f = reinterpret_cast<const int16_t*>(src + (y + kQpel[YF].start) * src_stride);
      int16_t* o = out + y * out_stride;
      for_each_chunk(w,
        [&](int x) { st8(o + x, qpel_s16<YF, false>(f + x, src_stride, ns1)); },
        [&](int x) { st4(o + x, qpel_s16<YF, true >(f + x, src_stride, ns1)); },
        [&](int x) { o[x] = static_cast<int16_t>(qpel_scalar<YF>(f + x, src_stride) >> shift1); });
    }
  }
  else {
    alignas(16) int16_t tmp[kTmpRows * kTmpStride];
    const int rows = h + kQpel[YF].n - 1;
    const uint16_t* s0 = src + kQpel[YF].start * src_stride;

    for (int r = 0; r < rows; r++) {
      qpel16_h_row<XF>(tmp + r * kTmpStride, s0 + r * src_stride, w, shift1, ns1);
    }

    const int32x4_t ns6 = vdupq_n_s32(-6);
    for (int y = 0; y < h; y++) {
      const int16_t* f = tmp + y * kTmpStride;
      int16_t* o = out + y * out_stride;
      for_each_chunk(w,
        [&](int x) { st8(o + x, qpel_s16<YF, false>(f + x, kTmpStride, ns6)); },
        [&](int x) { st4(o + x, qpel_s16<YF, true >(f + x, kTmpStride, ns6)); },
        [&](int x) { o[x] = static_cast<int16_t>(qpel_scalar<YF>(f + x, kTmpStride) >> 6); });
    }
  }
}


// ========================================================================
// Interpolation chroma (epel)
// ========================================================================

void put_epel_copy_8_neon(int16_t* out, ptrdiff_t out_stride,
                          const uint8_t* src, ptrdiff_t src_stride,
                          int w, int h, int mx, int my, int16_t* mcbuffer)
{
  copy_shift6_8(out, out_stride, src, src_stride, w, h);
}

void put_epel_copy_16_neon(int16_t* out, ptrdiff_t out_stride,
                           const uint16_t* src, ptrdiff_t src_stride,
                           int w, int h, int mx, int my, int16_t* mcbuffer, int bit_depth)
{
  // shift3 = Max(2, 14 - BitDepth) : pour BitDepth > 12, la valeur décalée ne
  // tient plus dans int16 et ce sont les variantes _16_32 qui sont appelées.
  copy_shift_16(out, out_stride, src, src_stride, w, h, std::max(2, 14 - bit_depth));
}

// Une seule fonction pour les variantes _h, _v et _hv, comme la version
// scalaire put_epel_hv_fallback (même table de dispatch).
void put_epel_hv_8_neon(int16_t* out, ptrdiff_t out_stride,
                        const uint8_t* src, ptrdiff_t src_stride,
                        int w, int h, int xF, int yF, int16_t* mcbuffer, int bit_depth)
{
  if (w > kMaxPb || h > kMaxPb || bit_depth != 8 ||
      xF < 0 || xF > 7 || yF < 0 || yF > 7 || (xF == 0 && yF == 0)) {
    // xF == yF == 0 n'est jamais appelé par motion.cc (copie dédiée) : on
    // laisse la référence traiter ce cas dégénéré pour garder la sémantique.
    put_epel_hv_fallback<uint8_t, int16_t>(out, out_stride, src, src_stride,
                                           w, h, xF, yF, mcbuffer, bit_depth);
    return;
  }

  if (yF == 0) {
    // horizontal seul, shift1 = 0
    const EpelCoef e = make_epel_coef(xF);
    for (int y = 0; y < h; y++) {
      const uint8_t* f = src + y * src_stride + kEpelStart;
      int16_t* o = out + y * out_stride;
      for_each_chunk(w,
        [&](int x) { st8(o + x, epel_u8<false>(f + x, 1, e)); },
        [&](int x) { st4(o + x, epel_u8<true >(f + x, 1, e)); },
        [&](int x) { o[x] = static_cast<int16_t>(epel_scalar(f + x, 1, e)); });
    }
  }
  else if (xF == 0) {
    // vertical seul sur pixels, vshift = shift1 = 0
    const EpelCoef e = make_epel_coef(yF);
    for (int y = 0; y < h; y++) {
      const uint8_t* f = src + (y + kEpelStart) * src_stride;
      int16_t* o = out + y * out_stride;
      for_each_chunk(w,
        [&](int x) { st8(o + x, epel_u8<false>(f + x, src_stride, e)); },
        [&](int x) { st4(o + x, epel_u8<true >(f + x, src_stride, e)); },
        [&](int x) { o[x] = static_cast<int16_t>(epel_scalar(f + x, src_stride, e)); });
    }
  }
  else {
    const EpelCoef eh = make_epel_coef(xF);
    const EpelCoef ev = make_epel_coef(yF);
    alignas(16) int16_t tmp[kTmpRows * kTmpStride];
    const int rows = h + 3;
    const uint8_t* s0 = src + kEpelStart * src_stride + kEpelStart;

    for (int r = 0; r < rows; r++) {
      const uint8_t* f = s0 + r * src_stride;
      int16_t* t = tmp + r * kTmpStride;
      for_each_chunk(w,
        [&](int x) { st8(t + x, epel_u8<false>(f + x, 1, eh)); },
        [&](int x) { st4(t + x, epel_u8<true >(f + x, 1, eh)); },
        [&](int x) { t[x] = static_cast<int16_t>(epel_scalar(f + x, 1, eh)); });
    }

    const int32x4_t ns6 = vdupq_n_s32(-6);
    for (int y = 0; y < h; y++) {
      const int16_t* f = tmp + y * kTmpStride;
      int16_t* o = out + y * out_stride;
      for_each_chunk(w,
        [&](int x) { st8(o + x, epel_s16<false>(f + x, kTmpStride, ev, ns6)); },
        [&](int x) { st4(o + x, epel_s16<true >(f + x, kTmpStride, ev, ns6)); },
        [&](int x) { o[x] = static_cast<int16_t>(epel_scalar(f + x, kTmpStride, ev) >> 6); });
    }
  }
}

void put_epel_hv_16_neon(int16_t* out, ptrdiff_t out_stride,
                         const uint16_t* src, ptrdiff_t src_stride,
                         int w, int h, int xF, int yF, int16_t* mcbuffer, int bit_depth)
{
  if (w > kMaxPb || h > kMaxPb || bit_depth < 9 || bit_depth > MC_MAX_BIT_DEPTH_INT16 ||
      xF < 0 || xF > 7 || yF < 0 || yF > 7 || (xF == 0 && yF == 0)) {
    put_epel_hv_fallback<uint16_t, int16_t>(out, out_stride, src, src_stride,
                                            w, h, xF, yF, mcbuffer, bit_depth);
    return;
  }

  const int shift1 = std::min(4, bit_depth - 8);
  const int32x4_t ns1 = vdupq_n_s32(-shift1);

  if (yF == 0) {
    const EpelCoef e = make_epel_coef(xF);
    for (int y = 0; y < h; y++) {
      const uint16_t* f = src + y * src_stride + kEpelStart;
      int16_t* o = out + y * out_stride;
      for_each_chunk(w,
        [&](int x) { st8(o + x, epel_u16<false>(f + x, 1, e, ns1)); },
        [&](int x) { st4(o + x, epel_u16<true >(f + x, 1, e, ns1)); },
        [&](int x) { o[x] = static_cast<int16_t>(epel_scalar(f + x, 1, e) >> shift1); });
    }
  }
  else if (xF == 0) {
    // Vertical seul : même subtilité que put_qpel_16_neon (pixels relus comme
    // int16 signés, comme le fait le tampon intermédiaire de la référence).
    const EpelCoef e = make_epel_coef(yF);
    for (int y = 0; y < h; y++) {
      const int16_t* f = reinterpret_cast<const int16_t*>(src + (y + kEpelStart) * src_stride);
      int16_t* o = out + y * out_stride;
      for_each_chunk(w,
        [&](int x) { st8(o + x, epel_s16<false>(f + x, src_stride, e, ns1)); },
        [&](int x) { st4(o + x, epel_s16<true >(f + x, src_stride, e, ns1)); },
        [&](int x) { o[x] = static_cast<int16_t>(epel_scalar(f + x, src_stride, e) >> shift1); });
    }
  }
  else {
    const EpelCoef eh = make_epel_coef(xF);
    const EpelCoef ev = make_epel_coef(yF);
    alignas(16) int16_t tmp[kTmpRows * kTmpStride];
    const int rows = h + 3;
    const uint16_t* s0 = src + kEpelStart * src_stride + kEpelStart;

    for (int r = 0; r < rows; r++) {
      const uint16_t* f = s0 + r * src_stride;
      int16_t* t = tmp + r * kTmpStride;
      for_each_chunk(w,
        [&](int x) { st8(t + x, epel_u16<false>(f + x, 1, eh, ns1)); },
        [&](int x) { st4(t + x, epel_u16<true >(f + x, 1, eh, ns1)); },
        [&](int x) { t[x] = static_cast<int16_t>(epel_scalar(f + x, 1, eh) >> shift1); });
    }

    const int32x4_t ns6 = vdupq_n_s32(-6);
    for (int y = 0; y < h; y++) {
      const int16_t* f = tmp + y * kTmpStride;
      int16_t* o = out + y * out_stride;
      for_each_chunk(w,
        [&](int x) { st8(o + x, epel_s16<false>(f + x, kTmpStride, ev, ns6)); },
        [&](int x) { st4(o + x, epel_s16<true >(f + x, kTmpStride, ev, ns6)); },
        [&](int x) { o[x] = static_cast<int16_t>(epel_scalar(f + x, kTmpStride, ev) >> 6); });
    }
  }
}


// ========================================================================
// Prédiction pondérée (8.5.3.3.4), sortie 8 bits
// ========================================================================

// Uni-prédiction par défaut : Clip1((in + 32) >> 6).
// sqrshrun calcule (in + 32) >> 6 avec arrondi en précision interne étendue
// (pas de débordement) puis sature dans [0, 255] : identique à Clip1_8bit.
void put_unweighted_pred_8_neon(uint8_t* dst, ptrdiff_t dst_stride,
                                const int16_t* src, ptrdiff_t src_stride,
                                int w, int h)
{
  for (int y = 0; y < h; y++) {
    const int16_t* s = src + y * src_stride;
    uint8_t* d = dst + y * dst_stride;

    for_each_chunk(w,
      [&](int x) { vst1_u8(d + x, vqrshrun_n_s16(vld1q_s16(s + x), 6)); },
      [&](int x) { store4_u8(d + x, vqrshrun_n_s16(vcombine_s16(vld1_s16(s + x), vdup_n_s16(0)), 6)); },
      [&](int x) { d[x] = static_cast<uint8_t>(Clip1_8bit((s[x] + 32) >> 6)); });
  }
}

// Bi-prédiction par défaut : Clip1((a + b + 64) >> 7).
//
// a + b peut dépasser int16. On utilise une addition saturante (sqadd) :
// toute somme >= 32576 donne 255 après (s + 64) >> 7, et toute somme négative
// donne 0. La saturation à ±32767/-32768 ne change donc jamais le résultat
// final, ce qui évite d'élargir en 32 bits (2x plus d'instructions).
void put_weighted_pred_avg_8_neon(uint8_t* dst, ptrdiff_t dst_stride,
                                  const int16_t* src1, const int16_t* src2,
                                  ptrdiff_t src_stride, int w, int h)
{
  for (int y = 0; y < h; y++) {
    const int16_t* a = src1 + y * src_stride;
    const int16_t* b = src2 + y * src_stride;
    uint8_t* d = dst + y * dst_stride;

    for_each_chunk(w,
      [&](int x) {
        vst1_u8(d + x, vqrshrun_n_s16(vqaddq_s16(vld1q_s16(a + x), vld1q_s16(b + x)), 7));
      },
      [&](int x) {
        const int16x4_t s4 = vqadd_s16(vld1_s16(a + x), vld1_s16(b + x));
        store4_u8(d + x, vqrshrun_n_s16(vcombine_s16(s4, vdup_n_s16(0)), 7));
      },
      [&](int x) { d[x] = static_cast<uint8_t>(Clip1_8bit((a[x] + b[x] + 64) >> 7)); });
  }
}

// Partie commune des prédictions pondérées explicites : résultat int32 par
// voie, à saturer ensuite. Les poids |w| <= 255 tiennent dans int16
// (bornes vérifiées par le parseur, slice.cc), d'où smlal 16x16 -> 32.
inline uint16x8_t clamp_u16(int32x4_t lo, int32x4_t hi)
{
  // sqxtun : saturation dans [0, 65535]
  return vcombine_u16(vqmovun_s32(lo), vqmovun_s32(hi));
}

// Vrai si les paramètres sont dans le domaine où les noyaux NEON sont exacts.
inline bool wp_params_ok(int w, int log2WD)
{
  return w >= INT16_MIN && w <= INT16_MAX && log2WD >= 1 && log2WD <= 30;
}

// Uni-prédiction pondérée : Clip1(((in * w + 2^(log2WD-1)) >> log2WD) + o)
void put_weighted_pred_8_neon(uint8_t* dst, ptrdiff_t dst_stride,
                              const int16_t* src, ptrdiff_t src_stride,
                              int width, int height, int w, int o, int log2WD)
{
  if (!wp_params_ok(w, log2WD)) {
    put_weighted_pred_8_fallback(dst, dst_stride, src, src_stride, width, height, w, o, log2WD);
    return;
  }

  const int16_t w16 = static_cast<int16_t>(w);
  const int32x4_t rnd = vdupq_n_s32(1 << (log2WD - 1));
  const int32x4_t ns  = vdupq_n_s32(-log2WD);
  const int32x4_t off = vdupq_n_s32(o);

  for (int y = 0; y < height; y++) {
    const int16_t* s = src + y * src_stride;
    uint8_t* d = dst + y * dst_stride;

    for_each_chunk(width,
      [&](int x) {
        const int16x8_t v = vld1q_s16(s + x);
        const int32x4_t lo = vaddq_s32(vshlq_s32(vmlal_n_s16(rnd, vget_low_s16(v), w16), ns), off);
        const int32x4_t hi = vaddq_s32(vshlq_s32(vmlal_high_n_s16(rnd, v, w16), ns), off);
        vst1_u8(d + x, vqmovn_u16(clamp_u16(lo, hi)));   // uqxtn : [0, 255]
      },
      [&](int x) {
        const int32x4_t lo = vaddq_s32(vshlq_s32(vmlal_n_s16(rnd, vld1_s16(s + x), w16), ns), off);
        store4_u8(d + x, vqmovn_u16(clamp_u16(lo, lo)));
      },
      [&](int x) {
        d[x] = static_cast<uint8_t>(Clip1_8bit(((s[x] * w + (1 << (log2WD - 1))) >> log2WD) + o));
      });
  }
}

// Bi-prédiction pondérée : Clip1((a*w1 + b*w2 + ((o1+o2+1) << log2WD)) >> (log2WD+1))
void put_weighted_bipred_8_neon(uint8_t* dst, ptrdiff_t dst_stride,
                                const int16_t* src1, const int16_t* src2, ptrdiff_t src_stride,
                                int width, int height,
                                int w1, int o1, int w2, int o2, int log2WD)
{
  if (!wp_params_ok(w1, log2WD) || !wp_params_ok(w2, log2WD)) {
    put_weighted_bipred_8_fallback(dst, dst_stride, src1, src2, src_stride,
                                   width, height, w1, o1, w2, o2, log2WD);
    return;
  }

  // Même calcul de l'arrondi que la référence (décalage sur non signé).
  const int rnd_s = static_cast<int>(static_cast<unsigned int>(o1 + o2 + 1) << log2WD);
  const int16_t w1_16 = static_cast<int16_t>(w1);
  const int16_t w2_16 = static_cast<int16_t>(w2);
  const int32x4_t rnd = vdupq_n_s32(rnd_s);
  const int32x4_t ns  = vdupq_n_s32(-(log2WD + 1));

  for (int y = 0; y < height; y++) {
    const int16_t* a = src1 + y * src_stride;
    const int16_t* b = src2 + y * src_stride;
    uint8_t* d = dst + y * dst_stride;

    for_each_chunk(width,
      [&](int x) {
        const int16x8_t va = vld1q_s16(a + x);
        const int16x8_t vb = vld1q_s16(b + x);
        int32x4_t lo = vmlal_n_s16(vmlal_n_s16(rnd, vget_low_s16(va), w1_16), vget_low_s16(vb), w2_16);
        int32x4_t hi = vmlal_high_n_s16(vmlal_high_n_s16(rnd, va, w1_16), vb, w2_16);
        vst1_u8(d + x, vqmovn_u16(clamp_u16(vshlq_s32(lo, ns), vshlq_s32(hi, ns))));
      },
      [&](int x) {
        int32x4_t lo = vmlal_n_s16(vmlal_n_s16(rnd, vld1_s16(a + x), w1_16), vld1_s16(b + x), w2_16);
        lo = vshlq_s32(lo, ns);
        store4_u8(d + x, vqmovn_u16(clamp_u16(lo, lo)));
      },
      [&](int x) {
        d[x] = static_cast<uint8_t>(Clip1_8bit((a[x] * w1 + b[x] * w2 + rnd_s) >> (log2WD + 1)));
      });
  }
}


// ========================================================================
// Prédiction pondérée, sortie 9..12 bits (intermédiaires int16)
// ========================================================================

// Uni-prédiction par défaut : Clip((in + offset1) >> shift1), shift1 = Max(2, 14-BitDepth).
// srshl par -shift1 réalise l'arrondi (in + 2^(shift1-1)) >> shift1 en précision
// interne étendue (pas de débordement int16).
void put_unweighted_pred_16_neon(uint16_t* dst, ptrdiff_t dst_stride,
                                 const int16_t* src, ptrdiff_t src_stride,
                                 int w, int h, int bit_depth)
{
  // Les intermédiaires int16 n'existent que jusqu'à MC_MAX_BIT_DEPTH_INT16 ;
  // au-delà (ou appel inattendu), on délègue à la référence scalaire.
  // Cela garantit aussi que la valeur max (2^BitDepth - 1) tient dans int16.
  if (bit_depth < 9 || bit_depth > MC_MAX_BIT_DEPTH_INT16) {
    put_unweighted_pred_16_fallback<int16_t>(dst, dst_stride, src, src_stride, w, h, bit_depth);
    return;
  }

  const int shift1 = std::max(2, 14 - bit_depth);
  const int offset1 = 1 << (shift1 - 1);
  const int16x8_t ns   = vdupq_n_s16(static_cast<int16_t>(-shift1));
  const int16x8_t zero = vdupq_n_s16(0);
  const int16x8_t maxv = vdupq_n_s16(static_cast<int16_t>((1 << bit_depth) - 1));

  for (int y = 0; y < h; y++) {
    const int16_t* s = src + y * src_stride;
    uint16_t* d = dst + y * dst_stride;

    for_each_chunk(w,
      [&](int x) {
        const int16x8_t r = vminq_s16(vmaxq_s16(vrshlq_s16(vld1q_s16(s + x), ns), zero), maxv);
        vst1q_u16(d + x, vreinterpretq_u16_s16(r));
      },
      [&](int x) {
        const int16x4_t r = vmin_s16(vmax_s16(vrshl_s16(vld1_s16(s + x), vget_low_s16(ns)),
                                              vget_low_s16(zero)), vget_low_s16(maxv));
        vst1_u16(d + x, vreinterpret_u16_s16(r));
      },
      [&](int x) {
        d[x] = static_cast<uint16_t>(Clip_BitDepth((s[x] + offset1) >> shift1, bit_depth));
      });
  }
}

// Bi-prédiction par défaut : Clip((a + b + offset2) >> shift2), shift2 = Max(3, 15-BitDepth).
// Même argument de saturation que la version 8 bits : pour BitDepth <= 12,
// (32767 + 2^(shift2-1)) >> shift2 >= 2^BitDepth, donc une somme saturée
// donne toujours la valeur max après écrêtage, et une somme négative 0.
void put_weighted_pred_avg_16_neon(uint16_t* dst, ptrdiff_t dst_stride,
                                   const int16_t* src1, const int16_t* src2,
                                   ptrdiff_t src_stride, int w, int h, int bit_depth)
{
  if (bit_depth < 9 || bit_depth > MC_MAX_BIT_DEPTH_INT16) {
    put_weighted_pred_avg_16_fallback<int16_t>(dst, dst_stride, src1, src2, src_stride,
                                               w, h, bit_depth);
    return;
  }

  const int shift2 = std::max(3, 15 - bit_depth);
  const int offset2 = 1 << (shift2 - 1);
  const int16x8_t ns   = vdupq_n_s16(static_cast<int16_t>(-shift2));
  const int16x8_t zero = vdupq_n_s16(0);
  const int16x8_t maxv = vdupq_n_s16(static_cast<int16_t>((1 << bit_depth) - 1));

  for (int y = 0; y < h; y++) {
    const int16_t* a = src1 + y * src_stride;
    const int16_t* b = src2 + y * src_stride;
    uint16_t* d = dst + y * dst_stride;

    for_each_chunk(w,
      [&](int x) {
        const int16x8_t s = vqaddq_s16(vld1q_s16(a + x), vld1q_s16(b + x));
        const int16x8_t r = vminq_s16(vmaxq_s16(vrshlq_s16(s, ns), zero), maxv);
        vst1q_u16(d + x, vreinterpretq_u16_s16(r));
      },
      [&](int x) {
        const int16x4_t s = vqadd_s16(vld1_s16(a + x), vld1_s16(b + x));
        const int16x4_t r = vmin_s16(vmax_s16(vrshl_s16(s, vget_low_s16(ns)), vget_low_s16(zero)),
                                     vget_low_s16(maxv));
        vst1_u16(d + x, vreinterpret_u16_s16(r));
      },
      [&](int x) {
        d[x] = static_cast<uint16_t>(Clip_BitDepth((a[x] + b[x] + offset2) >> shift2, bit_depth));
      });
  }
}

void put_weighted_pred_16_neon(uint16_t* dst, ptrdiff_t dst_stride,
                               const int16_t* src, ptrdiff_t src_stride,
                               int width, int height, int w, int o, int log2WD, int bit_depth)
{
  if (!wp_params_ok(w, log2WD) || bit_depth < 9 || bit_depth > 16) {
    put_weighted_pred_16_fallback<int16_t>(dst, dst_stride, src, src_stride,
                                           width, height, w, o, log2WD, bit_depth);
    return;
  }

  const int16_t w16 = static_cast<int16_t>(w);
  const int32x4_t rnd = vdupq_n_s32(1 << (log2WD - 1));
  const int32x4_t ns  = vdupq_n_s32(-log2WD);
  const int32x4_t off = vdupq_n_s32(o);
  const uint16x8_t maxv = vdupq_n_u16(static_cast<uint16_t>((1u << bit_depth) - 1));

  for (int y = 0; y < height; y++) {
    const int16_t* s = src + y * src_stride;
    uint16_t* d = dst + y * dst_stride;

    for_each_chunk(width,
      [&](int x) {
        const int16x8_t v = vld1q_s16(s + x);
        const int32x4_t lo = vaddq_s32(vshlq_s32(vmlal_n_s16(rnd, vget_low_s16(v), w16), ns), off);
        const int32x4_t hi = vaddq_s32(vshlq_s32(vmlal_high_n_s16(rnd, v, w16), ns), off);
        vst1q_u16(d + x, vminq_u16(clamp_u16(lo, hi), maxv));
      },
      [&](int x) {
        const int32x4_t lo = vaddq_s32(vshlq_s32(vmlal_n_s16(rnd, vld1_s16(s + x), w16), ns), off);
        vst1_u16(d + x, vmin_u16(vqmovun_s32(lo), vget_low_u16(maxv)));
      },
      [&](int x) {
        d[x] = static_cast<uint16_t>(Clip_BitDepth(((s[x] * w + (1 << (log2WD - 1))) >> log2WD) + o,
                                                   bit_depth));
      });
  }
}

void put_weighted_bipred_16_neon(uint16_t* dst, ptrdiff_t dst_stride,
                                 const int16_t* src1, const int16_t* src2, ptrdiff_t src_stride,
                                 int width, int height,
                                 int w1, int o1, int w2, int o2, int log2WD, int bit_depth)
{
  if (!wp_params_ok(w1, log2WD) || !wp_params_ok(w2, log2WD) || bit_depth < 9 || bit_depth > 16) {
    put_weighted_bipred_16_fallback<int16_t>(dst, dst_stride, src1, src2, src_stride,
                                             width, height, w1, o1, w2, o2, log2WD, bit_depth);
    return;
  }

  const int rnd_s = static_cast<int>(static_cast<unsigned int>(o1 + o2 + 1) << log2WD);
  const int16_t w1_16 = static_cast<int16_t>(w1);
  const int16_t w2_16 = static_cast<int16_t>(w2);
  const int32x4_t rnd = vdupq_n_s32(rnd_s);
  const int32x4_t ns  = vdupq_n_s32(-(log2WD + 1));
  const uint16x8_t maxv = vdupq_n_u16(static_cast<uint16_t>((1u << bit_depth) - 1));

  for (int y = 0; y < height; y++) {
    const int16_t* a = src1 + y * src_stride;
    const int16_t* b = src2 + y * src_stride;
    uint16_t* d = dst + y * dst_stride;

    for_each_chunk(width,
      [&](int x) {
        const int16x8_t va = vld1q_s16(a + x);
        const int16x8_t vb = vld1q_s16(b + x);
        const int32x4_t lo = vmlal_n_s16(vmlal_n_s16(rnd, vget_low_s16(va), w1_16), vget_low_s16(vb), w2_16);
        const int32x4_t hi = vmlal_high_n_s16(vmlal_high_n_s16(rnd, va, w1_16), vb, w2_16);
        vst1q_u16(d + x, vminq_u16(clamp_u16(vshlq_s32(lo, ns), vshlq_s32(hi, ns)), maxv));
      },
      [&](int x) {
        const int32x4_t lo = vmlal_n_s16(vmlal_n_s16(rnd, vld1_s16(a + x), w1_16), vld1_s16(b + x), w2_16);
        vst1_u16(d + x, vmin_u16(vqmovun_s32(vshlq_s32(lo, ns)), vget_low_u16(maxv)));
      },
      [&](int x) {
        d[x] = static_cast<uint16_t>(Clip_BitDepth((a[x] * w1 + b[x] * w2 + rnd_s) >> (log2WD + 1),
                                                   bit_depth));
      });
  }
}

}  // namespace


// ========================================================================
// Enregistrement dans la table d'accélération
// ========================================================================

void init_acceleration_functions_neon64_motion(struct acceleration_functions* accel)
{
  // --- prédiction pondérée ---
  accel->put_weighted_pred_avg_8  = put_weighted_pred_avg_8_neon;
  accel->put_unweighted_pred_8    = put_unweighted_pred_8_neon;
  accel->put_weighted_pred_8      = put_weighted_pred_8_neon;
  accel->put_weighted_bipred_8    = put_weighted_bipred_8_neon;

  accel->put_weighted_pred_avg_16 = put_weighted_pred_avg_16_neon;
  accel->put_unweighted_pred_16   = put_unweighted_pred_16_neon;
  accel->put_weighted_pred_16     = put_weighted_pred_16_neon;
  accel->put_weighted_bipred_16   = put_weighted_bipred_16_neon;

  // --- chroma ---
  accel->put_hevc_epel_8    = put_epel_copy_8_neon;
  accel->put_hevc_epel_h_8  = put_epel_hv_8_neon;
  accel->put_hevc_epel_v_8  = put_epel_hv_8_neon;
  accel->put_hevc_epel_hv_8 = put_epel_hv_8_neon;

  accel->put_hevc_epel_16    = put_epel_copy_16_neon;
  accel->put_hevc_epel_h_16  = put_epel_hv_16_neon;
  accel->put_hevc_epel_v_16  = put_epel_hv_16_neon;
  accel->put_hevc_epel_hv_16 = put_epel_hv_16_neon;

  // --- luma ---
#define DE265_SET_QPEL(x, y)                                         \
  accel->put_hevc_qpel_8 [x][y] = put_qpel_8_neon <x, y>;            \
  accel->put_hevc_qpel_16[x][y] = put_qpel_16_neon<x, y>;

  DE265_SET_QPEL(0,0) DE265_SET_QPEL(0,1) DE265_SET_QPEL(0,2) DE265_SET_QPEL(0,3)
  DE265_SET_QPEL(1,0) DE265_SET_QPEL(1,1) DE265_SET_QPEL(1,2) DE265_SET_QPEL(1,3)
  DE265_SET_QPEL(2,0) DE265_SET_QPEL(2,1) DE265_SET_QPEL(2,2) DE265_SET_QPEL(2,3)
  DE265_SET_QPEL(3,0) DE265_SET_QPEL(3,1) DE265_SET_QPEL(3,2) DE265_SET_QPEL(3,3)

#undef DE265_SET_QPEL

  // Les variantes _16_32 (BitDepth > 12) restent sur l'implémentation scalaire.
}
