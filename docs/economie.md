# Règles économiques de Nano

Ce document décrit les règles **déjà en vigueur** dans le code. Il ne propose aucun changement : toute modification de l'économie demande une décision explicite. Les équations de la section 6 sont vérifiées bloc par bloc par `nano economics-audit`.

## 1. Allocation initiale
| Réseau | Allocation au genesis |
|---|---|
| mainnet | 100 000 000 NANO : Founder 20M, Dev Reserve 10M, Staking Pool 30M, Distribution 40M |
| testnet | 1 100 000 000 NANO : les mêmes 100M, plus un Faucet de 1 000M |

**100M est une allocation initiale, pas un plafond d'offre.**

## 2. Émission
- À chaque bloc, le moteur crédite **2 NANO** (`2·10^18` wei) sur le **solde liquide** du `coinbase`, c'est-à-dire le proposeur (`src/engine.cpp`).
- Pas de plafond ni de réduction programmée. Avec `blockTime` = 12 s, cela fait au plus 2 × 2 628 000 = **5 256 000 NANO par an**, soit environ 5,3 % de l'allocation mainnet la première année. C'est un maximum : un bloc manqué n'émet rien.
- En BFT, les blocs n'ont pas d'oncles, donc pas de récompense d'oncle.

## 3. Frais (règles Shanghai)
- `baseFee × gasUsed` est **brûlé**.
- `(prix effectif − baseFee) × gas consommé` (le pourboire) va au `coinbase`.

## 4. Récompense liquide et dépôt de validation
- La récompense de bloc reste du solde liquide. Elle n'est **jamais** ajoutée automatiquement au dépôt de staking.
- `ProofOfStake::reward` incrémente bien le stake en mémoire, mais `sync_consensus` remplace ensuite chaque stake par le dépôt lu dans le contrat. **Le poids de vote est exactement le dépôt dans `NanoStaking`.**
- Pour augmenter son poids, un validateur doit appeler `addStake` avec ses fonds liquides.

## 5. Dépôts et pénalités (`NanoStaking`)
- `MIN_STAKE` = 10 000 NANO. Un validateur est actif si son dépôt est ≥ `MIN_STAKE` et qu'il n'est pas en sortie.
- Inscription ou ajout de stake : le dépôt est verrouillé `LOCK_BLOCKS` = 100 blocs.
- Sortie : retrait possible au bloc `max(exitAt + EVIDENCE_BLOCKS + 1, lockedUntil)`. Le dernier validateur actif ne peut pas sortir.
- Double vote : pénalité de `floor(dépôt / 10)` **une seule fois par validateur et par hauteur**, preuve recevable pendant `EVIDENCE_BLOCKS` = 100 blocs.
  - Arrondi : division entière, donc arrondie à l'avantage du validateur, au wei près.
  - Si le dépôt passe sous `MIN_STAKE`, le validateur est désactivé. Un `addStake` peut le réactiver s'il n'est pas en sortie.
- `forfeitedStake` cumule les pénalités. Ces fonds restent **définitivement immobilisés** dans le contrat : aucune fonction ne les retire, ni pour le rapporteur ni pour un administrateur. Ils restent comptés dans l'offre totale, mais ne circulent plus.
- `MAX_VALIDATORS` = 1 000 entrées conservées : prévu par Complexity-ML/nanoSOL#1, pas encore dans l'artefact du dépôt.

## 6. Équations vérifiées
Pour chaque bloc `n` :

```
offre(n) = offre(n-1) + 2 NANO − baseFee(n) × gasUsed(n)
solde(NanoStaking) = Σ dépôts + forfeitedStake
validateurs actifs du registre de consensus = validateurs actifs du contrat (dépôt ≥ MIN_STAKE)
stake de consensus(v) = dépôt(v) dans le contrat, pour chacun d'eux
```

`offre(n)` est la somme de tous les soldes de l'état au bloc `n`.

Vérification : `nano economics-audit <genesis.json> <base-arrêtée> [de] [à]`, en lecture seule. La commande ne s'applique qu'au profil BFT (`consensus: "pos"`) : en mode beacon il n'y a pas de récompense d'exécution, et en PoW des oncles peuvent être récompensés. Une fois le contrat déployé, un bloc sans registre de consensus enregistré est une violation. Les blocs dont l'état a été élagué sont comptés dans `skippedWithoutState`.

## 7. Limites connues de ces équations
- Un `SELFDESTRUCT` vers soi-même, ou un envoi forcé de fonds au contrat (bénéficiaire d'un `SELFDESTRUCT` ou `coinbase`), casserait respectivement la première ou la deuxième égalité. L'audit le signalerait alors comme une violation à examiner.
- Les règles de frais d'avant Paris ne sont pas couvertes : la commande refuse ces genesis.
