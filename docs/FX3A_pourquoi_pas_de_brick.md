# Pourquoi ce mod ne peut (quasiment) pas « bricker » ta caméra

> « Bricker », c'est transformer un appareil en presse-papier : le casser de façon
> **définitive**, au point qu'il ne redémarre plus. Ce document explique, simplement mais
> précisément, pourquoi ce mod open-gate **ne peut pas** faire ça — et quels filets de
> sécurité existent même si quelque chose se passe mal.

---

## En une phrase

**Le mod ne modifie jamais rien de permanent dans le « cerveau » de la caméra.** Il écrit
seulement dans sa **mémoire vive** (effacée dès qu'on coupe le courant) et dépose quelques
petits fichiers réversibles. Il ne touche **jamais** au firmware, au programme de démarrage
bas niveau, ni aux partitions système.

---

## 1. La règle d'or : tout l'effet vit dans la RAM

Imagine la caméra comme un ordinateur :

- Le **firmware** (le système d'exploitation gravé en usine) = le disque dur. **On n'y
  touche pas.**
- La **mémoire vive (RAM)** = un tableau blanc que la caméra remplit quand elle est allumée,
  et qui **s'efface complètement dès qu'on coupe le courant**.

Le mod écrit **uniquement sur le tableau blanc**. Débrider le capteur en 3:2, c'est changer
quelques valeurs dans la RAM pendant que la caméra tourne.

**Conséquence directe :** si quoi que ce soit se comporte mal pendant que le mod est actif —
image bizarre, blocage, couleur étrange — il suffit d'**enlever la batterie**. Le tableau
blanc s'efface, la caméra oublie tout ce que le mod a fait, et elle redémarre normalement.
Il n'y a **aucune trace permanente** d'une mauvaise écriture en RAM.

> C'est la différence fondamentale avec un vrai « brick » : un brick arrive quand on
> corrompt le **disque dur** (le firmware). Ici, on n'écrit **jamais** sur le disque dur
> du système.

---

## 2. Ce que le mod écrit « en dur », et pourquoi c'est inoffensif

Le mod a besoin de laisser **un petit peu** de choses sur la flash pour se relancer tout
seul au démarrage. Voici **exactement** tout ce qu'il pose, et pourquoi aucun n'est dangereux :

| Ce qui est posé | Où | Pourquoi c'est sans danger |
|---|---|---|
| Le petit programme `opengated` | `/setting` (zone réglages) | C'est juste un fichier. Il **ne tourne que s'il est lancé** ; s'il n'est pas lancé, il ne fait rien. On peut le supprimer. |
| **Une seule ligne** ajoutée à un script de démarrage existant | `/usr/bin/startBTCore.sh` | 503 octets, une ligne du genre « si le programme existe, lance-le ». On **sauvegarde d'abord la version d'origine** pour pouvoir la remettre à l'identique. |
| Quelques petits fichiers de réglage/compteurs | `/setting` | De simples fichiers de données. Supprimés à la désinstallation. |

**Ce que le mod ne fait JAMAIS :**

- ❌ écrire dans le firmware ou le bootloader (le programme de démarrage bas niveau) ;
- ❌ modifier les partitions ou écrire des secteurs bruts du disque système ;
- ❌ remplacer un programme système par un autre (il ajoute une ligne, il ne substitue rien) ;
- ❌ écrire sur la carte mémoire de façon destructive.

Autrement dit, **rien de ce qui pourrait empêcher la caméra de démarrer n'est jamais touché.**

---

## 3. La ligne de démarrage : pourquoi elle ne peut pas bloquer le boot

La seule modification « système » est **une ligne ajoutée** à un script qui, en gros, dit :

> « Si le programme `opengated` existe et est exécutable, lance-le en arrière-plan. »

Deux raisons pour lesquelles ça ne peut pas empêcher la caméra de démarrer :

1. **La ligne est conditionnelle.** Si le programme a été supprimé, la condition est fausse
   et il ne se passe **rien** — le script continue normalement.
2. **Le lancement est en arrière-plan** (`&`). Même si le programme plantait au démarrage,
   le script de démarrage **n'attend pas après lui** et poursuit sa route. La caméra finit
   d'allumer comme d'habitude.

De plus, cette ligne vit dans le script **du Bluetooth** : elle ne s'exécute que si le
Bluetooth est activé. Si tu n'actives jamais le Bluetooth, elle ne tourne même pas. (C'est
d'ailleurs pour ça qu'au début « rien ne se passait » : il fallait activer le Bluetooth.)

---

## 4. Trois filets de sécurité automatiques

Le programme a été conçu pour **se retirer tout seul** si quelque chose cloche, même sans
ordinateur :

1. **Deux démarrages sans carte mémoire d'affilée → il se désactive.** Logique : si tu veux
   t'en débarrasser et que tu n'as pas d'ordi sous la main, démarre deux fois sans carte.
2. **Deux plantages → il se retire.** S'il détecte qu'il a causé deux soucis, il arrête de
   se lancer et nettoie ses fichiers.
3. **Il n'écrit jamais pendant l'enregistrement vidéo.** La seule situation où écrire dans
   la mémoire d'imagerie peut faire planter la caméra, c'est quand le pipeline vidéo tourne.
   Le programme **refuse catégoriquement** d'écrire tant que la caméra est en mode vidéo
   actif. Cette barrière n'est jamais contournée.

---

## 5. La désinstallation remet 100 % d'origine — même après un reset

Le désinstalleur :

- remet le script de démarrage **exactement** dans son état d'usine (il embarque les octets
  d'origine, donc **ça marche même si un reset d'usine a effacé la sauvegarde**) ;
- supprime le programme et **tous** ses fichiers de réglage ;
- se termine par un message de confirmation « 100 % stock ».

Et si tu fais un **reset d'usine** de la caméra, cela efface déjà la zone réglages (donc le
programme et ses fichiers) — il ne reste au pire que la petite ligne conditionnelle du
script, qui, comme vu au §3, ne peut rien bloquer et que le désinstalleur enlève proprement.

---

## 6. « Et si le courant coupe en pleine installation ? »

C'est justement le scénario qui bricke les appareils quand on **flashe un firmware**… mais
ici **on ne flashe pas de firmware**. L'install ne fait qu'écrire un petit fichier et
patcher une ligne de texte sur une zone (`/setting`) toujours inscriptible, sans réécrire de
secteurs système. Au pire :

- le fichier `opengated` est écrit à moitié → il n'est pas exécutable / la condition du §3
  échoue → **rien ne se lance**, la caméra démarre normalement ;
- un fichier de réglage est écrit à moitié → il est **rejeté** à la relecture et on retombe
  sur les valeurs par défaut (Normal).

Dans tous les cas, **aucune étape ne laisse la caméra incapable de démarrer.**

---

## 7. Le seul vrai risque, et pourquoi il est bénin

Le seul comportement gênant observé était un **écran magenta pendant 1–2 s suivi d'une
extinction** (un ancien fichier de « de-squeeze » appliqué par-dessus le crop). Même ça :

- **ne casse rien** : la caméra se coupe par sécurité (watchdog) et redémarre ;
- a été **supprimé à la racine** dans la version finale (le de-squeeze a été entièrement
  retiré du mod) ;
- se règle de toute façon en **enlevant la batterie** (retour RAM propre).

C'est l'illustration parfaite du principe : même le « pire » bug du projet se résout en
**coupant le courant**, parce que tout vit dans la RAM.

---

## Résumé pour un débutant

- Le mod joue sur la **mémoire vive** → **couper le courant = tout redevient normal**.
- Il **ne touche jamais** au firmware, au bootloader ni aux partitions système → **pas de
  brick possible**.
- Ce qu'il pose « en dur » = **un fichier + une ligne de texte réversibles**, avec sauvegarde.
- Il **se retire tout seul** (2 boots sans carte, ou 2 plantages) et **refuse d'écrire en
  vidéo**.
- La **désinstallation** remet 100 % d'origine, même après un reset d'usine.

> **En cas de doute, un seul geste : enlève la batterie 10 secondes.** C'est le bouton
> « annuler » universel de ce mod.
