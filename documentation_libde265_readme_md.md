# libde265 — Implémentation Open Source du Codec Vidéo H.265 / HEVC

[![Licence LGPL v3](https://img.shields.io/badge/Licence-LGPL%20v3-blue.svg)](https://www.gnu.org/licenses/lgpl-3.0)
[![Standard](https://img.shields.io/badge/Codec-H.265%20%2F%20HEVC-green.svg)]()

## 📋 Qu'est-ce que ce dépôt ?

Ce dépôt (`https://github.com/Trak-unixbased/libde265.git`) est un **fork** du projet officiel [`strukturag/libde265`](https://github.com/strukturag/libde265). 

**libde265** est une implémentation open source complète, écrite à partir de zéro en C/C++, du standard de compression vidéo **H.265 / HEVC** (*High Efficiency Video Coding*). Ce dépôt maintenu par **Trak-unixbased** met à disposition les sources de la bibliothèque afin de faciliter son intégration, sa compilation personnalisée et son déploiement sur des environnements Unix/Linux (notamment sur architectures ARM64/SBC comme Rockchip RK3588, CIX, ou plateformes x86_64).

---

## 🎯 À quoi sert ce projet ?

L'objectif principal de `libde265` est de fournir un **décodeur logiciel H.265/HEVC performant, léger et portable**, exposant une API C simple pour une intégration directe dans d'autres logiciels multimédias.

### Fonctionnalités principales :
* **Décodage complet H.265 / HEVC :** Prise en charge de la quasi-totalité des flux conformes aux profils standards (Main, Main 10, etc.).
* **Multithreading avancé :** Support du traitement parallèle par fronts d'onde (**WPP** - *Wavefront Parallel Processing*) et par tuiles (*Tile-based multithreading*).
* **Optimisations matérielles (SIMD) :** Accélération par instructions vectorielles **SSE, AVX2 et AVX-512** sur architectures x86, ainsi que des optimisations **NEON** sur architectures ARM.
* **Écosystème multimédia :** Sert de moteur de décodage sous-jacent à des projets majeurs tels que `libheif` (gestion des images `.heic` / `.heif`), GStreamer, VLC, ou encore FFmpeg.
* **Outils d'analyse inclus :**
  * `dec265` : Un lecteur en ligne de commande léger pour tester et décoder des flux bruts H.265.
  * `sherlock265` : Un lecteur vidéo graphique (basé sur Qt) permettant d'inspecter visuellement le flux HEVC (arbres de codage CU, vecteurs de mouvement, modes de prédiction intra/inter).

---

## 🛠️ Pré-requis

Avant de compiler et d'installer le projet, assurez-vous de disposer des outils et dépendances nécessaires sur votre système Linux/Unix.

### Pré-requis obligatoires (pour la bibliothèque principale) :
* **Git** (pour cloner le dépôt)
* **Compilateur C/C++** (`gcc` / `g++` ou `clang`)
* **Système de build :** `CMake` ($\ge 3.10$) **OU** la suite `Autotools` (`autoconf`, `automake`, `libtool`, `make`, `pkg-config`)

### Dépendances optionnelles (pour les outils d'exemple et l'affichage) :
* `libsdl2-dev` : Pour l'affichage vidéo direct avec l'outil `dec265`.
* `qtbase5-dev` (ou Qt4) : Requis uniquement si vous souhaitez compiler l'inspecteur visuel `sherlock265`.
* `libswscale-dev` (FFmpeg) ou `libvideogfx-dev` : Requis pour la conversion d'espace colorimétrique (YUV vers RGB) dans `sherlock265`.

### Installation des pré-requis sur Debian / Ubuntu :
```bash
sudo apt update
sudo apt install -y git build-essential cmake autoconf automake libtool pkg-config
# Dépendances optionnelles pour les lecteurs de démonstration :
sudo apt install -y libsdl2-dev qtbase5-dev libswscale-dev
```

---

## 🚀 Installation et Compilation

### 1. Clonage du dépôt
```bash
git clone https://github.com/Trak-unixbased/libde265.git
cd libde265
```

### 2. Méthode A : Compilation avec CMake (Recommandée)
CMake permet une compilation rapide hors-source (*out-of-source*) et une configuration fine des modules à compiler.

```bash
# Création du répertoire de compilation
mkdir build && cd build

# Configuration du projet
cmake ..

# Compilation (utilise tous les cœurs CPU disponibles)
make -j$(nproc)

# Installation dans le système (par défaut dans /usr/local)
sudo make install

# Mise à jour du cache des bibliothèques partagées
sudo ldconfig
```

### 3. Méthode B : Compilation avec Autotools (Alternative Unix classique)
Si vous préférez utiliser les scripts GNU Autotools :

```bash
# Génération du script configure
./autogen.sh

# Configuration de l'environnement
./configure

# Compilation et installation
make -j$(nproc)
sudo make install
sudo ldconfig
```

---

## ⚙️ Configuration avancée

Lors de l'étape `cmake ..`, vous pouvez passer plusieurs options pour adapter la bibliothèque à vos besoins (notamment pour des systèmes embarqués ou des builds minimalistes) :

| Option CMake | Valeurs possibles | Description |
| :--- | :--- | :--- |
| `-DENABLE_DECODER` | `ON` / `OFF` | Active ou désactive la compilation de l'outil CLI `dec265` (Défaut : `ON`). |
| `-DENABLE_SHERLOCK265` | `ON` / `OFF` | Active ou désactive la compilation de l'interface graphique `sherlock265` (Défaut : `ON`). |
| `-DCMAKE_INSTALL_PREFIX` | `/usr` ou `/usr/local` | Définit le répertoire de destination lors du `make install`. |
| `-DCMAKE_BUILD_TYPE` | `Release` / `Debug` | Optimise le binaire pour la production (`Release`) ou inclut les symboles de débogage (`Debug`). |
| `-DFORCE_FULL_VISIBILITY` | `ON` / `OFF` | Exporte tous les symboles internes même en mode `Release` (utile pour le développement). |
| `-DDE265_LOG_LEVEL` | `error`, `info`, `debug`, `trace` | Définit le niveau de verbosité des journaux internes. |

**Exemple de configuration minimaliste (bibliothèque uniquement, optimisée pour la production) :**
```bash
cmake -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_INSTALL_PREFIX=/usr \
      -DENABLE_DECODER=OFF \
      -DENABLE_SHERLOCK265=OFF ..
```

---

## 💻 Mise en œuvre et Utilisation

### 1. Vérifier l'installation via `pkg-config`
Une fois installée, vous pouvez vérifier que la bibliothèque est correctement détectée par votre système :
```bash
pkg-config --modversion libde265
pkg-config --cflags --libs libde265
```

### 2. Tester le décodage avec `dec265`
Si vous avez compilé les exemples, vous pouvez décoder un flux vidéo brut H.265 (`.265` ou `.hevc`) :
```bash
# Lecture vidéo avec affichage SDL2 (si disponible)
dec265 mon_flux_video.hevc

# Mesure des performances de décodage (benchmark sans affichage)
dec265 -t $(nproc) -q mon_flux_video.hevc
```

### 3. Intégration dans un projet C / C++
Pour utiliser `libde265` dans votre propre application, incluez l'en-tête `<libde265/de265.h>` et liez votre binaire avec `-lde265`.

**Exemple minimaliste en C (`test_hevc.c`) :**
```c
#include <stdio.h>
#include <libde265/de265.h>

int main() {
    // Initialisation du contexte de décodage
    de265_decoder_context* ctx = de265_new_decoder();
    if (!ctx) {
        fprintf(stderr, "Erreur : Impossible d'initialiser le décodeur libde265.\n");
        return 1;
    }

    printf("Version de libde265 utilisée : %s\n", de265_get_version());

    // Configuration du multithreading (ex: 4 threads)
    de265_start_worker_threads(ctx, 4);

    // ... Injection des paquets NAL via de265_push_data() ...
    // ... Récupération des images décodées via de265_get_next_picture() ...

    // Libération des ressources
    de265_free_decoder(ctx);
    return 0;
}
```

**Compilation de l'exemple :**
```bash
gcc test_hevc.c -o test_hevc $(pkg-config --cflags --libs libde265)
./test_hevc
```

---

## 📄 Licence

* **Bibliothèque `libde265` :** Distribuée sous licence **GNU Lesser General Public License v3.0 (LGPL-3.0)** (voir le fichier `COPYING`).
* **Applications d'exemple (`dec265`, `sherlock265`) :** Distribuées sous licence **MIT**.