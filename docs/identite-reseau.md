# Identité du réseau et matrice de versions

`genesis/identity.json` est la référence publiée pour les opérateurs et les intégrateurs. La CI (job `make (nano)`) la recalcule avec le moteur C++ de la même révision et échoue au moindre écart.

## Monnaie native
- Ticker : **NPY**. Décimales : **18**. 1 NPY = 10^18 unités de base.
- Les montants sont des entiers exacts en unités de base, jamais des flottants. Exemple : 20 000 000 NPY = `20000000000000000000000000`.

## Contenu de `identity.json`
- **Réseaux** (`mainnet`, `testnet`) : fichier de genèse et son SHA-256, `chainId`, hash de genèse calculé par `nano init`, validateur de démarrage, adresse du contrat de staking, son déployeur, nonce et fenêtre de déploiement (blocs 1 à 256), borne du registre (`maxValidators`) et offre à la genèse.
- **Contrat `NanoStaking`** : commit nanoSOL, SHA-256 du source et de l'artefact, compilateur, EVM cible, `deployedCodeHash` (keccak-256 du code déployé, comparable à ce que renvoie `eth_getCode`) et `MAX_VALIDATORS`.

## Vérifier soi-même
```
nano init genesis/mainnet.json /tmp/nano-id    # blockHash doit égaler networks.mainnet.genesisHash
shasum -a 256 genesis/mainnet.json contracts/NanoStaking.json
```
Une fois le réseau lancé : `nano launch-check <URL> genesis/<réseau>.json contracts/NanoStaking.json` (voir `lancement-validateurs.md`).

## Mettre à jour
Toute modification d'une genèse, du contrat ou du moteur qui change ces valeurs doit régénérer `identity.json` dans la même PR. Ne jamais réutiliser un ancien hash de genèse.

## Artefact NanoStaking
Il est compilé dans nanoSOL avec `solc 0.8.28` (standard JSON, optimiseur 200 runs, `bytecodeHash: none`, EVM `paris`). La même procédure reproduit l'artefact précédent au bit près. Le bytecode est identique à celui de `forge build`.
