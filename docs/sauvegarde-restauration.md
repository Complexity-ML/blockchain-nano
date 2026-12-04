# Sauvegarde et restauration d'un validateur BFT

La base de chaîne et le journal de signature BFT d'un validateur se sauvegardent et se restaurent **ensemble**. Le journal seul ne suffit pas : les réservations de signature de blocs vivent dans la base de chaîne.

## Sauvegarde (nœud arrêté)

```
nano backup <genesis.json> <chain-db> <journal-db> <adresse-validateur> <nouveau-dossier>
```

- La commande prend le verrou RocksDB des deux bases : elle échoue si un nœud les utilise encore.
- Elle crée un checkpoint RocksDB cohérent de chaque base, puis vérifie les copies : l'historique doit être entièrement certifié.
- `manifest.json` enregistre l'identité de chaîne (chainId, hash du genesis), la pointe, les hauteurs du journal (position de vote, dernier vote) et le SHA-256 de chaque fichier.

## Restauration

1. Arrêter **toute** autre instance utilisant la même clé de validateur.
2. Relever la hauteur certifiée actuelle du réseau (`eth_blockNumber` sur un nœud sain).
3. Restaurer vers des dossiers neufs :

```
nano restore <genesis.json> <dossier-sauvegarde> <nouvelle-chain-db> <nouveau-journal-db> <hauteur-réseau>
```

La restauration :
- refuse une sauvegarde d'une autre chaîne, un fichier modifié, manquant ou en trop, ou une hauteur réseau inférieure à la sauvegarde ;
- vérifie que la chaîne restaurée est entièrement certifiée ;
- pose un **verrou de signature** à `hauteur-réseau + 1` dans les deux bases. Le nœud ne vote et ne signe aucun bloc à une hauteur inférieure ou égale, même si son journal restauré est ancien. Une autre copie de la clé a pu signer jusqu'à la première hauteur non certifiée, d'où le `+ 1`.

Les deux bases sont copiées et verrouillées dans des dossiers `*.restoring`, vérifiées, puis publiées : le journal d'abord, la chaîne ensuite. Si la restauration est interrompue :
- des dossiers `*.restoring` restent sur le disque et une nouvelle tentative les refuse : les inspecter, les supprimer, puis relancer ;
- si seul le journal a été publié, le nœud qui démarre recopie le verrou du journal dans sa nouvelle base de chaîne. Il ne peut donc pas signer en dessous.

Le verrou s'applique aussi à la re-signature d'un vote déjà réservé dans le journal restauré.

Le nœud restauré se synchronise d'abord. Il ne recommence à signer qu'une fois la chaîne au-delà du verrou. Le verrou ne fait que monter : une restauration ultérieure peut le relever, jamais l'abaisser.

## Ce qui n'est pas couvert

Rien n'empêche techniquement deux machines différentes d'utiliser la même clé en même temps. Le verrou RocksDB ne protège que les mêmes dossiers sur une même machine. Arrêter l'ancienne instance reste une étape opérateur obligatoire.
