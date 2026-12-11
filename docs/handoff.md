# HANDOFF — FX3A open-gate permanent (+ feuille de route portage FX3)

*Dernière mise à jour : 2026-12-08. Boîtier confirmé fonctionnel le 2026-12-04 (V3), V8 livrée.*

---

## 1. Objectif

Débrider le capteur du **Sony ILME-FX3A (firmware 2.02)** pour enregistrer en **open gate 3:2**
(3840 × 2560, pleine surface) alors que le firmware d'usine le bride en **16:9**. Le FX3
« classique » sait déjà faire l'open gate ; le FX3A non. On ajoute un petit *daemon* qui
réécrit **en RAM** les tables d'imagerie de la caméra à la demande, et qui se relance seul
au démarrage. Rien de permanent n'est écrit dans le firmware (voir `FX3A_pourquoi_pas_de_brick.md`).

**Geste final (V8) :** boot → Normal 16:9 ; en mode Photo, **maintien C1 ~1,5 s** → Open Gate 3:2 ;
re-maintien → Normal. Chaque vrai redémarrage repart en Normal.

---

## 2. État actuel du code

- **Version livrée : V8.** Daemon propre **2 états** (Normal ⇄ Open Gate 3:2), bascule sur
  **maintien C1 ~1,5 s** (`OG_C1_HOLD_TICKS = 15`), injection par le **hook in-place V3**
  (patch 503 o de `/usr/bin/startBTCore.sh`, aucun fichier neuf sur `/usr`, `libIMDB`
  intact). De-squeeze **retiré** (plus de magenta). Reboot → Normal (cold boot OK ;
  warm boot = résidu accepté, voir §5).
- **Validation hors-ligne :** A–E anti-brick **25/25** sur les octets exacts du daemon ; selftests
  USB install/uninstall **15/15** ; toutes les libs < 65520 o.
- **Empreintes SHA-256 :** daemon lean `ee02cc67…`, lib install `4bce913f…`,
  lib uninstall `fec6bf8e…` (daemon + install mis à jour par les correctifs d'audit ci-dessous ;
  uninstall/status inchangés).
- **Audit sécurité (danucalovj) — correctifs 🔴 appliqués :** (1) `reconcile()` re-teste le mode
  Movie périodiquement pendant l'application (plus seulement au début) et le rollback restaure aussi
  l'item échoué, avec vérification ; (2) Rule B durcie : la croix de crash n'est effacée que si le
  **même** `im.elf` est resté vivant ~60 s depuis la croix (liée à son pid + au tick de la croix), et
  `mark()` fait `fsync` pour que la croix atteigne la flash. Points 🟠/🟡 restants (override OFF,
  killall mid-apply, RAM-test écrit la trace sur `/setting`, chemin du status, docs) laissés à une PR
  de suivi.
- **Empreintes `startBTCore.sh` :** stock `e3fabc3c…` · patch V1–V4 `5d351573…` ·
  patch V5–V8 `cd69dd9c…`. L'installeur V8 accepte les trois en entrée et réécrit en V8.
- **Dépôt GitHub :** `~/Desktop/DEPOT/fx3a-open-gate` (`github.com/ImweBa/fx3a-open-gate`,
  branche `main`). Contient la V8 ; les règles de loader du kit upstream (fichier
  `AGENTS.md` / `CLAUDE.md`) sont condensées dans `SAFETY.md` ; lanceurs génériques
  (`install.command`, `deploy_permanent/`).
- **Licence & crédits (amont) :** le repo est **GPL v3** (dérivé du kit GPL v3
  `ArcaneLantern/fx3-open-gate-test` — site designs, record header, resolver `readcheck`,
  méthode d'écriture av-cam, runner USB, règles A–E). Crédits dans `LICENSE` + `NOTICE` +
  section *License & credits* du README : le kit et ses contributeurs (Seibeltron,
  jeromykovatana, ProjectFaceroll) + **Sony-PMCA-RE** (ma1co, MIT, via le kit). La source
  correspondante des libs est committée (`og_payload*.h`, `og_bt_stock.h`,
  `emu/gen_sites_fx3a_v2.py`). Le `startBTCore.sh` d'usine de Sony est embarqué dans la lib
  d'uninstall **uniquement pour la restauration** (fichier Sony non modifié, noté dans NOTICE).
  → **tout nouveau portage reste GPL v3 et garde ces crédits.**

> ⚠️ **Prérequis non-code mais vital :** le **Bluetooth doit être ON** (Mode avion OFF) sur
> la caméra, sinon le hook (dans le script de démarrage Bluetooth) n'est jamais exécuté et
> le daemon ne se lance pas. C'est ça qui a causé des jours de « rien de rien ».

---

## 3. Fichiers touchés / où est quoi

### Paquets locaux (`~/Desktop/FX3-search/`)
- **`install finale 8/`** — paquet V8 (autoritatif). Lanceurs `.command` + `v8_deploy/`.
  - `v8_deploy/opengated_fx3a.c` — source unique du daemon (3 modes de lancement selon argv).
  - `v8_deploy/installer.c` — install/uninstall ; whitelist du vieux patch `5d351573…` ;
    uninstall embarque les octets stock (`og_bt_stock.h`) → restaure in-place même après reset.
  - `v8_deploy/build_deploy_fx3a.py` — build (ziglang cc aarch64) ; génère `og_payload*.h`
    et `og_bt_stock.h` ; émet `opengated` (complet) + `opengated_lean` (flashé) + les libJit USB.
  - `v8_deploy/run_deploy_fx3a.py` — orchestrateur USB, SHA des libs re-pinnées inline.
  - Lanceurs : `opengate_PERMANENT_install_fx3a_V8.command`, `…uninstall…`, `ram_test…`, `status_check…`.
- `install finale 3/…7/` — historique (3 = base V3 de référence ; 6/7 = slot-51 abandonné).
- **Docs écrites cette session :** `FX3A_connaissances_firmware.md` (carnet technique complet),
  `FX3A_pourquoi_pas_de_brick.md` (vulgarisation sécurité), et ce `handoff.md`.

### Firmware déballé & kit (variables d'environnement)
- `FX3A_UNPACKED_DIR = …/fx3a_202_unpacked/firmware.tar_unpacked/0700_part_image/dev`
  - `nflasha3_unpacked/initrd.img_unpacked/sbin/init2` — init du **cold boot**.
  - `0300_partconf/partinf.conf` — labels de partitions (dont « Warm Boot Image » = nflasha5).
  - `0100_config/mount.conf` — montages (nflasha5 → `/wbi`, type `wbi`).
  - `0800_appli/setting/kemco.txt` — `wbimem=` / `wbi_memclr=` (régions RAM du snapshot).
- `FX3_KIT_DIR = …/fx3-open-gate-test-main` — kit USB **d'origine FX3 (7.02)** dont on a porté le daemon.
- Recherches d'adresses : `maj playback/…/designs/` (JSON par firmware : `nr{v,s}off_fx3_v1.json`, etc.).

### Build / environnement
- `python3 build_deploy_fx3a.py` depuis le `v8_deploy/` (ou `deploy_permanent/`).
- `/usr/bin/python3` a `ziglang` + `unicorn`. Shell = **zsh** (les tableaux associatifs
  `declare -A` échouent → utiliser une syntaxe portable).

---

## 4. Ce qui a été essayé

| Piste | Résultat |
|---|---|
| Détection carte « mmc uniquement » | ❌ FX3A = NVMe → toujours « pas de carte » → C1 mort. **Corrigé** (scan `mmc` **ou** `nvme`, lit `/dev/nvme0n1p1`). |
| `run_self_check()` sous `#ifndef OG_LEAN` | ❌ binaire flashé sans handler `--self-check` → install abort sans log. **Corrigé** (sorti du garde LEAN). |
| Hypothèse `/setting` en `noexec` | ❌ fausse (canary exec OK sur `/setting` et tmpfs). |
| V4/V4.1/V4.2 : persistance de mode, settle-boot, re-arm sortie-Movie (bandes grises au reboot) | partiellement OK mais complexité ; la V5+ a sidesteppé en bootant toujours Normal. |
| V5 « produit fini » : `reconcile` sur **tap court** faiblement débouncé | ❌ double-fire → **crash pipeline**. **Corrigé V5.1** (débounce structurel : N lectures consécutives + tir unique dans la branche « pressé »). |
| Fichier de-squeeze périmé appliqué sur le crop 3:2 | ❌ **écran magenta 1–2 s → extinction** (watchdog). **Corrigé V5.2** (de-squeeze retiré entièrement). |
| V5.3 « course de boot » (le daemon perdrait la course contre im.elf) | ❌ théorie **fausse** : le daemon n'est pas en retard, il **n'est jamais lancé au warm boot**. |
| **V6/V7 slot-51** : déposer `/usr/lib/libopengate.so` + repointer `libIMDB.so` | ❌ **abandonné** : un **fichier neuf sur `/usr` ne survit PAS au warm resume** (absent après cycle). Seule l'édition in-place d'un fichier existant survit. |
| Reset-au-warm-boot via saut arrière de `/proc/snsc_boot_time` | ❌ **ne marche pas** sur le boîtier (horloges restaurées depuis le snapshot, elles continuent, ne repartent pas de 0). Code laissé **inerte**. |
| NR-off (débruitage) porté de 7.02 | ❌ **inopérant** sur la sortie : drapeaux NR (BSS) ré-initialisés par le pipeline à l'entrée MOVIE ; écriture possible seulement en Photo. Abandonné (besoin d'une recette NR 2.02). |

**Découverte décisive :** le FX3A **reprend un snapshot RAM (`nflasha5`, « Warm Boot Image »)**
à presque chaque allumage (warm boot), même après retrait batterie. Les scripts d'init ne
tournent qu'au **cold boot**. Donc : (1) le hook `startBTCore.sh` ne lance le daemon qu'au
cold boot ; (2) la persistance réelle = le daemon **capturé dans le snapshot** après un cold
boot + extinction normale ; (3) **le Bluetooth OFF** empêchait le hook de tourner (c'était LE blocage).

---

## 5. Limites connues (ne pas forcer — c'est ce qui crashe)

1. **Mur « écrire en vidéo live » :** seul signal = `sysmode == MOVIE` ; aucun signal
   « vidéo en veille vs enregistrement ». `reconcile()` **refuse d'écrire en MOVIE** (ça
   crashe). → impossible : « booter direct en vidéo → open gate », et « NR agissant en vidéo ».
2. **1re entrée vidéo après cold boot ≠ open gate** (il faudrait écrire *en* MOVIE). Repasser
   une fois par Photo pour que le daemon ré-applique.
3. **Reboot→Normal garanti en WARM boot : non résolu, abandonné (OK utilisateur).** Résidu :
   après warm boot l'état peut être périmé (image 16:9 mais état « Open Gate ») → **un maintien
   C1 resynchronise**. Inoffensif.

---

## 6. Prochaine étape

- **Pour le FX3A :** le mod est **livré et fonctionnel**. Reste optionnel :
  - (facultatif) ajouter les 3 docs au dépôt GitHub (`docs/`).
  - (si un jour on y revient) résoudre le reset-au-warm-boot : il faut un **vrai signal de
    réveil** côté daemon. Pistes non essayées : un marqueur écrit par un hook qui, lui,
    tourne au resume (chercher dans `libIMDB.so` slot 51 `GetVersion_res` — mais côté
    *détection* seulement, pas comme launcher, puisque le launcher slot-51 est mort) ; ou un
    fichier horodaté comparé à l'uptime réel lu autrement que via `snsc_boot_time`.
- **Portages à venir (FX3, puis FX30 et FX6) :** voir §7. Même méthode, firmware différent →
  re-résoudre les sites par modèle. FX30/FX6 : voir §7.5.

---

## 7. 🔑 Firmware FX3 vs FX3A — tout pour porter le hack au FX3

> **Contexte important :** notre daemon a été **porté DEPUIS** le kit USB FX3 (7.02) vers le
> FX3A (2.02). Le FX3 « classique » fait **déjà** l'open gate nativement, et il existe un kit
> open-gate FX3 connu (`fx3-open-gate-test-main`). « Porter notre hack au FX3 » = apporter au
> FX3 **notre couche** : daemon permanent auto-lancé + **bascule C1 propre 2 états @ 1,5 s** +
> barrière anti-brick A–E + uninstall self-contained. L'essentiel de l'**architecture** est
> partagé entre les deux boîtiers (même famille Sony Cinema Line) ; ce qui change, ce sont les
> **versions de firmware (7.02 vs 2.02)** et donc les **adresses/sites** et quelques détails bas niveau.

### 7.1 Ce qui est (très probablement) IDENTIQUE → réutilisable tel quel

- **Modèle d'exécution :** toute la caméra tourne dans **`im.elf`** ; on s'y attache via
  `/proc/<pid>/mem`. L'effet est RAM-only, volatil, non destructif. → même daemon, même approche.
- **Mécanique cold/warm boot + snapshot :** très probablement la même famille (partition
  « Warm Boot Image », resume au lieu de rejouer l'init). **À VÉRIFIER** sur le firmware FX3 :
  labels dans `0300_partconf/partinf.conf`, montage `wbi` dans `0100_config/mount.conf`,
  régions `wbimem=` dans `kemco.txt`. Si identique → même stratégie de persistance
  (cold boot + extinction normale pour capturer le daemon).
- **Hook de lancement :** le patch **in-place de `startBTCore.sh`** (script de démarrage
  Bluetooth) devrait exister aussi. → même technique d'injection, **même prérequis Bluetooth ON**.
  **À VÉRIFIER :** présence et contenu de `/usr/bin/startBTCore.sh` sur le FX3, et recalculer
  les 3 SHA (stock / patché) pour ce firmware.
- **Zones flash :** `/setting` (nflasha2, vfat RW), `/usr` (RO → remount RW), reset d'usine
  qui vide `/setting` mais pas `/usr`. **À VÉRIFIER** mais probablement identique.
- **Barrière A–E anti-brick, uninstall self-contained, filets auto-remove** (2 boots sans
  carte / 2 crashes) : logique **portable telle quelle** (c'est de la logique, pas des adresses).
- **Débounce C1 structurel** (N lectures consécutives + tir unique) : portable tel quel.
- **Code touche C1 :** `FX3_KEY_CUSTOM1 = 0x66` (via `InfraInput`). Probablement le même
  keycode Sony, **mais l'adresse se re-trouve à chaque boot** de toute façon → la routine
  `find_c1_addrs` se re-scanne, donc robuste au changement de firmware. **À VÉRIFIER :** que
  0x66 est bien C1 sur FX3 (le scan InfraInput le confirmera).

### 7.2 Ce qui CHANGE entre 7.02 (FX3) et 2.02 (FX3A) → à refaire/recaler

- **Toutes les adresses mémoire et chaînes de pointeurs** sont spécifiques au firmware :
  - crop capteur via `l5_resolve_records` (chaîne IMAGER → CTRL_DRVPARAM → …) ;
  - conteneur/aspect aux adresses fixes ;
  - drapeaux NR (sur 2.02 : `CamNrv` 0x1435ce0, `CamNrOnOff` 0x1a45770), de-squeeze
    `DOM_CP` 0x1df7b8.
  → **Pour le FX3, re-résoudre tous ces sites** avec les JSON de recherche (`maj playback/…/designs/`)
  **du firmware FX3**, et/ou re-désassembler (capstone/unicorn). **Ne jamais réutiliser une
  adresse 2.02 sur 7.02.**
- **Détection carte :** FX3A = **NVMe** (`/dev/nvme0n1p1`). Le FX3 utilise peut-être encore
  **mmc** (ancienne énumération). Le code scanne déjà `mmc` **ou** `nvme` → devrait couvrir
  les deux, mais **à vérifier** sur le FX3 quel périphérique bloc im.elf ouvre réellement.
- **NR-off :** le port 7.02→2.02 s'est révélé **non-effectif** sur 2.02 (site NR différent /
  ré-init en Movie). Sur le FX3 (7.02), la recette NR **d'origine** est peut-être la bonne —
  mais c'est **de toute façon soumis au mur « écriture en vidéo »** (NR ré-inité à l'entrée
  MOVIE). À tester séparément.
- **LIB_MAX = 65520 o par lib USB :** contrainte identique ; surveiller la taille des libs en
  reportant (le daemon FX3 peut différer en taille selon le nombre de sites).

### 7.3 Recette de portage rapide (ordre conseillé)

1. **Déballer le firmware FX3 (7.02)** comme on l'a fait pour 2.02 ; vérifier la mécanique
   snapshot (§7.1) et le `startBTCore.sh` (présence + SHA stock).
2. **Confirmer l'architecture partagée** : im.elf, /setting RW, /usr remount, warm boot.
   Si tout concorde, **90 % de notre couche se porte sans modification**.
3. **Re-résoudre les sites open-gate FX3** (crop capteur + conteneur/aspect) depuis les JSON
   de recherche FX3 et/ou le kit `fx3-open-gate-test-main` (qui vise déjà le FX3) → c'est la
   source la plus directe des bonnes adresses 7.02.
4. **Recompiler le daemon** avec ces sites, garder tel quel : C1 (re-scan), débounce, 2 états,
   reconcile (refus MOVIE), A–E, uninstall, auto-remove.
5. **Recalculer les SHA** (`startBTCore.sh` FX3, libIMDB si besoin) et les pins dans l'installeur.
6. **RAM test d'abord** (`--ram-test`, sans A–E) sur le boîtier FX3 pour prouver C1 + open
   gate, **puis** flasher la version lean. **Toujours Bluetooth ON** avant le cold boot.
7. **Même validation** : A–E 25/25 sur les octets FX3, selftests 15/15, libs < 65520 o.

### 7.4 Pièges à ne PAS refaire (valables sur les deux boîtiers)

- Ne pas croire que le patch `startBTCore.sh` est relu « à chaque réveil » → il ne tourne
  qu'au **cold boot** ; la persistance vient du **snapshot**.
- Ne pas déposer de **fichier neuf sur `/usr`** (ne survit pas au warm resume) → **toujours
  in-place** sur un fichier existant.
- Ne jamais mettre `reconcile()` sur un front faiblement débouncé → crash. Débounce structurel.
- Ne jamais écrire en **MOVIE**. Ne jamais réintroduire la boucle d'auto-ré-application ~1 s.
- Activer le **Bluetooth** avant d'espérer voir le hook tourner.
- Prouver en **RAM** avant de flasher.

### 7.5 Au-delà du FX3 : FX30 et FX6

Même famille Sony Cinema Line → **la couche (daemon permanent, bascule C1, A–E, uninstall)
se porte de la même façon** ; seuls changent le firmware et donc les adresses/sites.

- **FX30** (APS-C) : très proche du FX3A côté système (même génération). Attention : capteur
  **APS-C** → la géométrie open-gate (ratio, crop, `outsz`/encoder) et les records L5 sont
  **différents**, à re-résoudre entièrement. Le reste (im.elf, snapshot, hook `startBTCore.sh`
  + Bluetooth ON, carte NVMe) devrait être identique — **à vérifier** sur son firmware déballé.
- **FX6** (plein format, boîtier différent) : vérifier d'abord que l'**architecture est bien la
  même** (im.elf, « Warm Boot Image », script de démarrage BT). Le boîtier et les boutons
  diffèrent → le **code touche** (ici C1 = 0x66) et les bus d'entrée peuvent changer ; la routine
  `find_c1_addrs` re-scanne de toute façon, mais confirmer le mapping bouton. Sites open-gate à
  re-résoudre comme pour les autres.
- **Dans tous les cas :** déballer le firmware du modèle → confirmer §7.1 → re-résoudre les sites
  (§7.2) → recompiler (§7.3) → **RAM test puis flash**, Bluetooth ON. Chaque portage **reste GPL
  v3** et conserve les crédits amont (voir §2).

---

## 8. Mémoire persistante (déjà enregistrée)

- `fx3a-permanent-loader-architecture.md` — split RAM/permanent, pattern RAM→permanent, carte V1–V4.
- `fx3a-debugging-discoveries.md` — faits non-évidents #1–#19 (carte NVMe, self-check, `g_ae_inert`,
  #16 snapshot nflasha5, #18 Bluetooth OFF = le vrai blocage, #19 V8).
