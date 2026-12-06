Je clone le dépôt, je l'analyse, je corrige ce qui pose problème pour aarch64 (Orange Pi 6 Plus / CIX CD8180), puis je vérifie la compilation et je produis le script de paquet .deb.

Le compilateur croisé aarch64 et qemu sont en place. Je lance une première compilation croisée « telle quelle » pour établir l'état de départ.

La base compile déjà sans erreur en Release. Je cherche maintenant les vrais problèmes : avertissements en mode strict, usage de `HAVE_ARM64`/NEON, et comportements dépendants de l'architecture.

Les 10 combinaisons (5 flux × mono/multi-thread) sont bit-exactes sur aarch64. Je vérifie si je peux générer des flux 10 bits, puis je passe un contrôle UBSan/ASan.

Plantage sous qemu avec UBSan en statique — souvent un artefact du lien statique \+ sanitizer. Je refais en dynamique pour trancher.

UBSan fonctionne sous qemu et `dec265 -h` tourne : le plantage pendant le décodage est donc à investiguer sérieusement. Je compare avec la même instrumentation sur x86 et en mono-thread.

x86 est propre sous ASan+UBSan, mais la version aarch64 instrumentée plante même en mono-thread. Je trace avec gdb-multiarch pour localiser le crash.

Aucun comportement indéfini détecté sur aarch64. Je génère des flux 10 bits / 12 bits et 4:2:2 / 4:4:4 avec x265 pour couvrir les chemins `uint16_t` et `_16_32`.

Je regarde l'outil `acceleration-speed` du dépôt (banc d'essai qui compare les noyaux accélérés à la référence) et la façon dont `motion.cc` appelle les noyaux.

Assez de contexte. Je structure le travail.

Avant d'écrire les noyaux de prédiction pondérée, je vérifie les plages garanties par le parseur pour les poids et dénominateurs (pour décider des gardes défensives).

Je simplifie une garde redondante dans `put_unweighted_pred_16_neon` (deux tests successifs de la profondeur de bits).

Maintenant l'intégration CMake et le branchement dans `decctx.cc`.

Je corrige ma propre insertion : le `if(FALSE)` pour rééquilibrer les blocs est un mauvais montage (le message « SIMD disabled » s'afficherait toujours). Je restructure proprement.

Compilation croisée aarch64 avec le nouveau module (Release, puis avertissements stricts sur les nouveaux fichiers).

Maintenant le test différentiel, avec pages de garde `PROT_NONE` autour des données source pour détecter physiquement toute sur-lecture.

Je fais remonter les échecs dans le code de retour de la suite de tests, et j'enregistre le nouveau test.

Compilation aarch64 avec les outils de développement, puis exécution de la suite de tests sous qemu.

Le qemu d'Ubuntu est compilé sans support des plugins. Je me rabats sur un chronométrage sous qemu, en le présentant pour ce qu'il est : indicatif seulement.

Le cas qui déclenchait UBSan est désormais propre, et la vérification MD5 (`-c`) fonctionne toujours sur les flux valides. Je relance une deuxième campagne de fuzzing avec une autre graine.

Place au script de paquet. Je vérifie d'abord les licences (pour les fichiers `copyright` Debian) et ce que fournit `dpkg-buildflags` (durcissement de sécurité).

Je retire un détour inutile (une ligne `Pre-Depends` ajoutée puis supprimée) avant de tester le script.

Syntaxe et ShellCheck propres. J'exécute le script en conditions réelles : construction croisée arm64 complète, avec les tests lancés sous qemu.

Construction croisée complète réussie, tests passés sous qemu. J'inspecte les paquets produits : métadonnées, contenu, et durcissement effectif du binaire ARM (RELRO, BIND\_NOW, PAC/BTI).

Dépendances correctes et versionnées. Test d'installation réelle par `apt` (remplacement du paquet Ubuntu), utilisation, puis désinstallation propre.

Je mets à jour le README : il affirmait des optimisations NEON « sur ARM » alors qu'elles n'existaient qu'en 32 bits ; j'y ajoute la section aarch64 et le paquet .deb.

Puis les corrections du README.

Je relis l'ensemble du diff des fichiers existants pour une revue finale.

Tout est vert sur l'état final. Je prépare les livrables : un patch unique applicable avec `git apply`, et une archive contenant chaque fichier créé ou modifié **dans son intégralité**.

Je construis aussi les paquets arm64 à partir de l'état final des sources, pour un test immédiat sur la carte (le script exécuté sur la carte elle-même reste préférable, voir plus bas).

La compilation pour aarch64 réussit (GCC 13 et Clang 18, 0 avertissement) et le script `.deb` fonctionne. Je n'avais pas la carte : tout a été compilé en croisé et testé sous émulation qemu. **Je n'ai donc aucune mesure de vitesse réelle.**

## **Ce que l'analyse a montré**

Sur aarch64, le décodeur d'origine marchait déjà correctement : ses sorties étaient identiques à celles de x86 et de ffmpeg, et UBSan (le détecteur de comportements indéfinis) ne signalait rien. Le vrai problème était ailleurs :

1. **Aucune accélération NEON en 64 bits.** Le README annonce « NEON sur ARM », mais seul l'ARM 32 bits en avait. Sur le CIX CD8180, tout tournait donc en code scalaire. Le profilage montre que la compensation de mouvement représente environ 60 % du temps sur une vidéo normale.  
2. **Une commande du README produisait un binaire sans aucune optimisation.** `cmake ..` sans type de compilation donne un décodeur plusieurs fois plus lent. Le type par défaut est maintenant `Release`.  
3. **Un défaut trouvé par fuzzing dans `sei.cc`.** Avec un type de hash « réservé » dans le flux, le programme avait un comportement indéfini et la vérification du hash passait en silence. C'est corrigé : ces messages sont maintenant ignorés, comme la norme le demande.  
4. **La suite de tests renvoyait toujours 0\.** Un test en échec ne pouvait donc jamais faire échouer une CI.  
5. **Le README décrivait une compilation Autotools** qui n'existe plus dans le dépôt.

## **Ce que j'ai ajouté**

* **Module `libde265/arm64/`** : accélération NEON de l'interpolation luma et chroma, des copies et de la prédiction pondérée, de 8 à 12 bits. J'ai utilisé les fonctions intrinsèques plutôt que de l'assembleur, pour que le code reste maintenable.  
  * **Aucune lecture mémoire hors du bloc.** C'est indispensable : sur ARM, les images n'ont pas d'octets de marge en fin de mémoire (`MEMORY_PADDING` vaut 0), alors que le code x86 en dispose.  
  * **Résultats identiques bit à bit** au code de référence.  
* **Test `dev-tools/test-motion.cc`** : 123 584 cas, 0 échec. Les données sont placées contre des pages mémoire interdites, donc toute lecture en trop fait planter le test. J'ai vérifié qu'un défaut introduit exprès est bien détecté.  
* **`scripts/build-deb.sh`** : il compile avec le durcissement Ubuntu (dont la protection PAC des retours de fonction sur ARMv9), lance les tests avant de créer les paquets, puis produit `libde265-0`, `libde265-dev` et `libde265-examples`.  
  * Installé pour de vrai avec apt : il remplace proprement la version d'Ubuntu, sans casser GStreamer, et fonctionne avec `pkg-config` comme avec `find_package`.  
* **Option `-mtune=cortex-a720`** (ne modifie que l'ordre des instructions, le binaire reste utilisable sur tout ARM 64 bits) et **job de CI sur de vrai matériel ARM64 de GitHub**.

## **Vérifications**

* **Décodage** : 20 sur 20 identiques à la référence x86 (8, 10 et 12 bits ; 4:2:0, 4:2:2, 4:4:4 ; un ou plusieurs threads).  
* **Robustesse** : 650 flux corrompus, aucun plantage, UBSan propre.  
* **Non-régression x86** : sortie identique à l'original.

**Vitesse** : qemu ne permet pas de mesurer le gain. D'après le profil, je m'attends à environ 1,6 à 2 fois plus rapide sur des vidéos avec mouvement, et presque rien sur des images seules. C'est une estimation. Pour le mesurer sur la carte (`-0` force le code scalaire, chaque commande affiche les images par seconde) :

```sh
dec265 -q -0 video.h265 ; dec265 -q video.h265
```

## **Sur la carte**

```sh
git apply libde265-aarch64-orangepi6plus.patch
./scripts/build-deb.sh
sudo apt install ./dist/*.deb
```

Les paquets compilés ici marchent pour un test rapide. Le script lancé sur la carte fera mieux : GCC 15 y accepte `cortex-a720`, les dépendances seront versionnées et la protection BTI pourra rester dans le binaire (ici, la glibc de compilation croisée la fait disparaître ; PAC reste actif).

La contrainte « 401 / 403 sur jeton » ne s'applique pas : libde265 est un décodeur vidéo sans HTTP ni authentification, donc je n'ai rien inventé de ce côté.

Fichiers envoyés :

* `libde265-orangepi6plus-fichiers.tar.gz` : les 18 fichiers créés ou modifiés, chacun en entier  
* `libde265-aarch64-orangepi6plus.patch`  
* `neon-motion.cc`  
* `build-deb.sh`  
* `libde265-0_1.1.3-0trak1_arm64.deb`  
* `libde265-dev_1.1.3-0trak1_arm64.deb`  
* `libde265-examples_1.1.3-0trak1_arm64.deb`

Prochaine étape possible : l'IDCT et le SAO restent en scalaire (environ 10 % du temps). On peut les passer en NEON avec la même méthode de test.

