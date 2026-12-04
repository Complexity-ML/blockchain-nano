# Lancer des validateurs réels

## 1. Avant le genesis
- Les valeurs de référence (hash de genèse, contrat, ticker NPY, 18 décimales) sont publiées dans `genesis/identity.json` ; voir `identite-reseau.md`.
- Choisir le genesis (`genesis/mainnet.json` ou `genesis/testnet.json`) et publier son hash. `nano init <genesis> <db-temporaire>` affiche `blockHash`.
- `stakingContract` doit être l'adresse CREATE d'un compte du genesis : sur mainnet, le Founder au nonce 0, et non la clé de validateur, qui ne détient pas de fonds. Vérifier avec `nano wallet deployment-address <keyfile> <nonce>`.
- `stakingQueryRules` version 3 : `maxValidators` doit être égal à `NanoStaking.MAX_VALIDATORS`.

## 2. Démarrage
1. Le validateur bootstrap démarre seul. Le compte déployeur envoie ensuite `contracts/NanoStaking.hex` comme **première transaction**, **entre les blocs 1 et 256**, avec au moins `MIN_STAKE` :
   `nano rpc <URL> deploy <keyfile> contracts/NanoStaking.hex 120 10000`.
   Hors de cette fenêtre, le constructeur refuse.
2. Vérifier avec `nano launch-check <URL> <genesis.json> contracts/NanoStaking.json`. La commande est en lecture seule. Elle contrôle :
   - l'identité de la chaîne et les pairs ;
   - l'adresse et le bytecode du contrat, et son lien avec cette chaîne ;
   - la borne du registre, et l'égalité entre le registre du nœud et celui du contrat ;
   - la **répartition réelle du poids** : combien de validateurs dépassent 1/3 et 2/3 du stake.

## 3. Ajouter un validateur
- Chaque nœud a sa propre identité P2P (`/var/lib/nano/peer.key`, dans le volume) et son propre journal BFT persistant (`/var/lib/nano/bft-journal`).
- La clé de validateur reste **hors du dépôt**, dans un fichier d'environnement : `NANO_VALIDATOR_ENV_FILE=/chemin/sûr/validator.env`, qui contient `NANO_VALIDATOR_KEY=...`.
- Renseigner `bootnodes` dans `deploy/docker/validator.json` avec les multiaddrs des nœuds existants.
- Démarrer : `docker compose -f compose.yaml -f deploy/docker/compose.validator.yaml up -d`.
- S'inscrire sans permission : `nano rpc <URL> stake-register <keyfile> <contrat> 10000`. Le nœud reste observateur. Il **ne vote qu'à partir du moment où il apparaît dans l'ensemble de validateurs certifié**.

## 4. Exposition réseau
- Seul le port P2P (30303) est public. Le RPC est publié uniquement sur `127.0.0.1` (`compose.yaml`). Ne pas l'exposer : il sert à l'échange BFT et ne doit pas être joignable depuis Internet.
- Pas de `wallets` ni de `dev_mode` sur un validateur.

## 5. Avant de considérer le lancement valide
`launch-check` doit renvoyer `"ok": true` sur chaque nœud. En particulier, le contrôle `no single validator can block finality` exige qu'aucun validateur ne détienne plus d'un tiers du stake actif.
