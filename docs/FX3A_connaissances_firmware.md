# FX3A 2.02 — Open-Gate permanent : tout ce qu'on a appris

> Carnet de bord technique de la recherche et du mod « open-gate permanent » sur le
> Sony ILME-FX3A, firmware 2.02. Écrit pour que quelqu'un qui reprend le projet dans
> six mois retrouve *pourquoi* chaque chose marche comme ça, pas seulement *comment*.

---

## 1. Le but du mod

Le FX3 « classique » peut enregistrer en **open gate 3:2** (toute la surface du capteur,
3840 × 2560), le FX3A non — le firmware bride le capteur en **16:9**. Le mod ajoute un
petit programme (un *daemon*) qui, à la demande, **réécrit en mémoire vive** les tables
d'imagerie de la caméra pour débrider le capteur, puis permet de revenir en 16:9. Rien
n'est gravé dans le capteur ni dans le firmware d'usine : tout se passe dans la RAM de la
caméra pendant qu'elle tourne.

Le geste final retenu (**V8**) :

- Boot → la caméra démarre en **Normal 16:9**.
- En **mode Photo**, **maintien du bouton C1 ~1,5 s** → bascule en **Open Gate 3:2**.
- Re-maintien 1,5 s → retour Normal. Pas d'état intermédiaire, pas de magenta.
- Chaque vrai redémarrage repart en Normal (il faut refaire le geste).

---

## 2. Anatomie du firmware FX3A (ce qu'il faut savoir)

### 2.1 L'application caméra = `im.elf`

Tout le temps réel de la caméra (capteur, exposition, enregistrement, menus, boutons)
tourne dans un gros processus Linux : **`im.elf`**. Le daemon du mod ne « remplace » rien :
il s'attache à `im.elf` via `/proc/<pid>/mem` et écrit quelques octets précis dans sa
mémoire. C'est pour ça que l'effet est **non destructif et volatil** : couper le courant =
`im.elf` meurt = la mémoire est perdue = tout redevient stock.

### 2.2 Les partitions internes (flash)

| Partition | Rôle | Montée sur | Accès |
|---|---|---|---|
| `/dev/nflasha2` | **`/setting`** — réglages + nos fichiers | vfat | **RW en permanence** (pas de remount) |
| `/dev/nflasha3` | `initrd` / init du **cold boot** | — | lecture |
| `/dev/nflasha5` | **« Warm Boot Image »** (snapshot ~300 MB) | fs type `wbi` → `/wbi` | géré par le kernel |
| `/usr` | binaires système (dont `startBTCore.sh`) | — | RO, **remount RW** pour patcher |

Faits non-évidents, tous vérifiés :

- **`/setting` est toujours inscriptible** (vfat RW). C'est là qu'on pose le daemon
  (`/setting/opengated`) et ses fichiers. Un **reset d'usine VIDE `/setting`**.
- **`/usr` est en lecture seule** et doit être remonté RW pour être patché. Un **reset
  d'usine NE touche PAS `/usr`** → un patch posé dans `/usr` survit à un reset.
- **`/setting` ET tmpfs sont exec-capables** (on a testé avec une « canary » : l'hypothèse
  `noexec` était fausse).

### 2.3 La carte mémoire n'est pas dans `/proc/mounts`

`im.elf` ouvre la carte en **périphérique bloc brut**. Sur le **FX3A la CFexpress
s'énumère en NVMe** : `/dev/nvme0n1p1` (CFexpress = NVMe-over-PCIe), **pas** en `mmc`
comme sur d'anciens boîtiers. La détection de carte doit scanner `/proc/partitions` pour
un nom contenant `mmc` **ou** `nvme` (blocs > 1024). *Première grosse perte de temps :* une
détection « mmc uniquement » renvoyait toujours « pas de carte », ce qui désarmait tout le
mod (voir §4, `g_ae_inert`) → symptôme « C1 ne fait rien de rien ».

---

## 3. LE point central : cold boot vs warm boot (le snapshot)

C'est la découverte qui a tout débloqué, et la plus contre-intuitive.

### 3.1 La caméra ne « démarre » presque jamais vraiment

Le FX3A fait de l'**hibernation / suspend-to-disk**. La partition `nflasha5` (« Warm Boot
Image ») est un **instantané figé de la RAM**. Un allumage normal — **et même après avoir
retiré la batterie**, car le snapshot vit sur la flash — est un **warm boot** : le kernel
**restaure l'instantané et reprend où il en était**. Il ne **rejoue PAS** la séquence
d'init froide (`init2` → `bootin.elf` → la lib qui lance les scripts de démarrage).

Un vrai **cold boot** (qui rejoue l'init) n'arrive que dans des cas particuliers : mode
service, flash de firmware, ou certaines combinaisons d'extinction. C'est pour ça que :

> Un script de démarrage patché ne s'exécute **qu'au cold boot**. Aux allumages suivants
> (warm), il est simplement « déjà là » dans le snapshot.

### 3.2 Comment le daemon « persiste » réellement

1. On patche un script lancé **au cold boot** (`startBTCore.sh`) pour qu'il démarre le daemon.
2. Au prochain **cold boot**, le script tourne → le daemon se lance → il tourne dans la RAM.
3. On **éteint normalement** la caméon avec le daemon vivant → le kernel **capture le
   daemon dans le snapshot nflasha5**.
4. Dès lors, **chaque warm boot reprend le daemon** avec le reste de la RAM. Il n'a plus
   jamais besoin d'être relancé par un script.

C'est la **« conversion RAM → permanent »** : prouver le comportement en RAM, puis le
faire capturer par un cycle cold-boot + extinction normale.

### 3.3 Ce qui NE survit PAS au warm resume (piège V6)

Le snapshot sert `/usr` depuis l'arbre de *dentries* en cache. Conséquence vérifiée sur le
boîtier :

- **Un fichier NEUF sur `/usr`** (ex. `/usr/lib/libopengate.so`) **ne survit pas** au warm
  resume → absent après un cycle. La piste « slot-51 » (déposer une nouvelle lib et
  repointer `libIMDB.so`) était **morte-née** pour cette raison : elle crashait ou
  disparaissait.
- **Seule l'édition IN-PLACE d'un fichier EXISTANT** (même inode, mêmes blocs) survit.
  D'où le hook final : on **patche sur place** `startBTCore.sh` (déjà présent), on n'ajoute
  aucun fichier dans `/usr`.

---

## 4. Le hook de lancement : `startBTCore.sh` (et le Bluetooth !)

### 4.1 Où on accroche le daemon

Le daemon est lancé par **une seule ligne ajoutée in-place** dans `/usr/bin/startBTCore.sh`
(patch de **503 octets**, même inode) :

```sh
[ -x /setting/opengated ] && /setting/opengated --from-fserr </dev/null >/dev/null 2>&1 &
```

L'installeur sauvegarde d'abord les octets stock pour une restauration exacte.

### 4.2 LE vrai blocage : le Bluetooth doit être ALLUMÉ

`startBTCore.sh` est le **script de démarrage du cœur Bluetooth**. L'init ne l'appelle au
boot **que si le Bluetooth est actif**. Si le Bluetooth est **OFF** (ou **Mode avion ON**)
— ce qui est **souvent le cas par défaut sur FX3** — le script n'est **jamais exécuté**,
donc le hook ne tourne jamais, donc le daemon ne se lance jamais, **quel que soit le nombre
de cold/warm boots**.

C'est ça, et pas la mécanique du snapshot seule, qui a produit des jours de « rien de rien ».

> **Correctif utilisateur :** Menu → **Réseau → Fonction Bluetooth → ON**, **Mode avion → OFF**,
> puis un vrai cold boot. Une fois le BT allumé, le hook in-place a marché immédiatement.

### 4.3 Les trois familles de `startBTCore.sh` (empreintes SHA-256)

| État | SHA-256 (début) | Taille |
|---|---|---|
| **Stock** (d'usine) | `e3fabc3c…` | 503 o |
| Patch **V1–V4** | `5d351573…` | 503 o |
| Patch **V5–V8** | `cd69dd9c…` | 503 o |

L'installeur V8 **accepte les trois comme point de départ** : stock, patch V8, **ou vieux
patch V1–V4** (`5d351573…`). Ce dernier cas est important : un reset d'usine ne nettoie pas
`/usr`, donc un boîtier flashé en V3 garde son vieux patch après reset ; sans le
whitelister, l'install V8 abortait sur `!! startBTCore.sh SHA mismatch`. L'installeur le
réécrit in-place en patch V8.

---

## 5. Le daemon : comment il agit

### 5.1 Trois façons de tourner (même source `opengated_fx3a.c`)

- **RAM test** (`--ram-test`) : écrit dans `/tmp_wbshd` (tmpfs), lancé là, **sans** la
  barrière de sécurité A–E ni la réclamation de boot. Sert à **prouver le comportement
  avant de flasher**. Réversible à 100 % : un cold boot sans carte efface tout.
- **Permanent** (flashé) : `/setting/opengated`, lancé par le hook, **avec** toute la
  barrière A–E.
- **probe / status** : diagnostics en lecture seule.

Build : `python3 build_deploy_fx3a.py` (compilateur `ziglang cc`, cible aarch64). Deux
binaires : `opengated` (complet, avec diagnostics) embarqué par les lanceurs de test, et
`opengated_lean` (allégé, c'est **celui qu'on flashe**). La version lean compile out les
diagnostics pour tenir sous le plafond de taille des libs USB.

### 5.2 Le bouton C1

- Code touche : `FX3_KEY_CUSTOM1 = 0x66`, trouvé en scannant `InfraInput`.
- **Son adresse change à chaque boot** (im.elf réalloue) → le daemon la **re-trouve toutes
  les ~2 s**.
- Geste V8 : **maintien ~1,5 s** = `OG_C1_HOLD_TICKS = 15` (ticks de ~100 ms).
- **Déclenchement dans la branche « pressé »**, après N lectures *consécutives* « pressé »,
  avec un drapeau `toggled_while_held` → **un seul déclenchement par appui** (il faut
  relâcher puis ré-appuyer pour re-déclencher). Ce débounce structurel est **vital** :
  mettre `reconcile()` sur un front faiblement débouncé (tap court mal filtré de la V5)
  laissait un faux contact tirer **deux reconcile coup sur coup → crash du pipeline**.
- C1 n'est traité **que si `sysmode != MOVIE`** (on n'écrit jamais pendant la vidéo live).

### 5.3 `reconcile()` : la bascule des modes

`reconcile()` vérifie que **tous les garde-fous valent la valeur stock** avant toute
écriture, puis applique le mode demandé. V8 n'a que **2 modes atteignables** :
**OFF (16:9)** ⇄ **OPEN_GATE (3:2)**. Les écritures touchent :

- le **conteneur / aspect** à des **adresses fixes** (ça « colle » bien), et
- le **crop capteur** via une **chaîne de pointeurs vivante** (`l5_resolve_records` :
  IMAGER → CTRL_DRVPARAM → …).

### 5.4 Pourquoi le reset-au-reboot et pourquoi Normal au démarrage

- Un **cold boot** repart forcément en Normal (aucune persistance de mode : `boot_mode=OFF`).
- Cas « la caméra se réveille mais `im.elf` redémarre » : le daemon vit encore et croyait
  être en Open Gate alors que le pipeline a rechargé du stock. Correctif : quand le pid de
  `im.elf` change, on remet l'état interne à OFF (**on n'écrit RIEN** dans la caméra, elle
  est déjà revenue en 16:9). L'utilisateur re-maintient C1 pour re-rentrer.

---

## 6. Les murs qu'on ne peut PAS franchir (honnête)

Ces limites sont **fondamentales** sur ce firmware sans reverse-engineering plus poussé
(outils absents sur ce Mac). Il ne faut **pas** les forcer : c'est ce qui crashe.

1. **Le mur « écrire pendant la vidéo live ».** Le seul signal de mode est `sysmode`
   (`== MOVIE` = vidéo). Il n'existe **aucun** signal « vidéo en veille » vs « vidéo en
   train d'enregistrer ». `reconcile()` **refuse toute écriture en MOVIE** : écrire les
   tables d'imagerie pendant que le pipeline vidéo tourne **crashe la caméra**. Deux choses
   sont donc impossibles sans un signal plus fin : (a) « booter directement en vidéo live →
   open gate » ; (b) le NR-off agissant réellement sur la sortie vidéo.
2. **La toute première entrée vidéo après un cold boot ne peut pas être open gate** — il
   faudrait une écriture *en* MOVIE (= le mur). La vidéo reconstruit des tables capteur
   stock fraîches ; il faut repasser une fois par Photo pour que le daemon ré-applique.
3. **NR-off** reste inopérant sur la sortie : les drapeaux NR sont des mots runtime (BSS)
   **ré-initialisés par le pipeline vidéo** à l'entrée MOVIE. Le daemon ne peut écrire qu'en
   Photo → la vidéo les remet à zéro. (Les écritures octet elles-mêmes sont correctes, pas
   un bug d'endianness.) Abandonné : il faudrait une recette NR 2.02 connue-bonne.
4. **Reboot → Normal garanti même en WARM boot : non résolu, abandonné (OK utilisateur).**
   Au warm resume, `im.elf` garde son pid et le patch open-gate survit dans le snapshot →
   la remise à Normal basée sur « im.elf a redémarré » ne se déclenche pas. Tentative :
   détecter le réveil via un **saut en arrière de `/proc/snsc_boot_time`** → **ne marche
   pas** sur le boîtier (à la reprise d'hibernation ces horloges sont restaurées depuis le
   snapshot et **continuent**, elles ne repartent pas de 0). Le code de détection est laissé
   mais **inerte** (ne se déclenche jamais → inoffensif). Résidu accepté : après un warm
   boot, l'état peut être périmé (image déjà 16:9 mais état « Open Gate ») → **un maintien
   C1 resynchronise**.

---

## 7. Erreurs commises et leçons (pour ne pas les refaire)

- **Détection carte mmc-only** → C1 mort. Toujours inclure `nvme` sur FX3A.
- **`run_self_check()` dans `#ifndef OG_LEAN`** → le binaire flashé n'avait pas le handler
  `--self-check`, l'install abortait sans log. Sortir le self-check du garde LEAN.
- **`reconcile` sur un front faiblement débouncé (V5 tap court)** → double-fire → crash.
  Toujours : débounce **structurel** (N lectures consécutives + tir unique), jamais un
  simple minuteur court. **Ne jamais** réintroduire la boucle d'auto-ré-application ~1 s
  (elle crashait, et le capteur « av-cam » fait de fausses lectures « stock » sur ce boîtier).
- **Fichier de de-squeeze périmé** (`/setting/open_gate_dsq.dat`) appliqué par-dessus le
  crop 3:2 → **écran magenta 1–2 s puis extinction** (watchdog). Correctif V5.2 : de-squeeze
  **retiré entièrement**, `dsq_load` jamais appelé au boot → fichier périmé ignoré. Utiliser
  le de-squeeze anamorphique **natif** de la caméra à la place.
- **Croire que le patch startBTCore in-place est relu « à chaque réveil »** → faux : il ne
  tourne qu'au **cold boot** (le reste vient du snapshot). Misconception corrigée.
- **Plafond de taille des libs USB (`LIB_MAX = 65520 o` par lib).** C'est un vrai mur
  d'ingénierie. La lib d'install est à ~65,3 KB. Il a fallu : (a) remplacer un `scanf`
  flottant par un parse entier, (b) mettre les octets stock de `startBTCore.sh` dans la lib
  **d'uninstall** (15 KB, de la place) et **pas** dans la lib d'install. Surveiller la taille
  à chaque ajout ; couper les diagnostics « full-only » si besoin.
- **tmpfs pas encore monté au tout début du cold boot** → `/tmp_wbshd` absent → les logs et
  la réclamation de boot échouent en silence. Leçon : **absence de log ≠ daemon jamais
  lancé**. Le daemon attend maintenant que le RAM-disk soit inscriptible avant d'écrire.

---

## 8. Carte des versions (pour s'y retrouver)

| Version | Idée directrice | Statut |
|---|---|---|
| V1–V2 | premier daemon permanent, hook startBTCore in-place | superseded |
| **V3** | **4 modes** en cycle (Normal / 3:2 / 3:2+NRoff / NRoff), maintien 1,5 s ; reboot→Normal | base de référence, marchait |
| V4 / V4.1 / V4.2 | persistance du mode, settle-boot, re-arm en sortie de Movie (pour les « bandes grises » au reboot) | expérimental |
| V5 → V5.3 | « produit fini » 2 modes, tap court ; puis corrections : crash double-fire (V5.1), de-squeeze retiré = fin du magenta (V5.2), course de boot (V5.3) | superseded |
| V6 / V7 | slot-51 (nouvelle lib sur `/usr`) pour survivre au warm boot | **abandonné** (fichier neuf sur `/usr` ne survit pas) |
| **V8** | daemon propre **2 modes @ maintien 1,5 s** + **injection V3 in-place** ; installeur tolère l'ancien patch ; uninstall embarque le stock | **version finale livrée** |

**Empreintes V8** : daemon lean `36453f65…`, lib install `7f077cd1…`, lib uninstall `fec6bf8e…`.
Validation hors-ligne : A–E 25/25 sur les octets exacts V8, selftests USB 15/15, toutes les
libs < 65520 o.

---

## 9. Où est quoi

- **Dépôt GitHub** : `~/Desktop/DEPOT/fx3a-open-gate` (remote `github.com/ImweBa/fx3a-open-gate`,
  branche `main`). Contient la V8. Les règles de loader du kit upstream (fichier
  `AGENTS.md` / `CLAUDE.md`) sont condensées dans `SAFETY.md` ; noms de lanceurs
  génériques (`install.command`, `deploy_permanent/`).
- **Paquets locaux** : `FX3-search/install finale 8/` = paquet V8 (lanceurs +
  `v8_deploy/`). Les anciens `install finale 3/…7/` restent pour l'historique.
- **Firmware déballé** : `fx3a_202_unpacked/firmware.tar_unpacked/0700_part_image/dev`
  (variable `FX3A_UNPACKED_DIR`). Fichiers clés cités : `nflasha3_unpacked/.../sbin/init2`
  (init cold boot), `0300_partconf/partinf.conf` (labels de partitions), `0100_config/mount.conf`.
- **Kit USB** : `fx3-open-gate-test-main` (variable `FX3_KIT_DIR`).

---

## 10. Procédure d'installation (rappel)

1. **Bluetooth ON** (Réseau → Fonction Bluetooth → ON, Mode avion → OFF). *Sans ça, rien ne se lance.*
2. Passer en **mode Photo**.
3. **Vérifier le modèle** (`compat_check`).
4. **Installer** (`install`, taper `FLASH FX3A`).
5. **Éteindre et retirer la batterie ~10 s**, puis la remettre.
6. C'est prêt : en Photo, **maintenir C1 ~1,5 s** pour basculer Normal ↔ Open Gate 3:2.

Désinstallation toujours disponible (`uninstall` → 100 % stock, même après un reset d'usine,
car la lib d'uninstall embarque les octets stock). Voir le second fichier
(**pourquoi on ne peut quasiment pas bricker**) pour le détail des filets de sécurité.
