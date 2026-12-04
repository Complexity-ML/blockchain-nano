# Finalité BFT

Sur une genèse `bftVersion: 1`, la finalité est **immédiate** : un bloc n'entre dans la chaîne canonique qu'avec un certificat de commit, c'est-à-dire des precommits signés par plus des deux tiers du poids de l'ensemble de validateurs du **parent**. Le nœud vérifie ce certificat avant d'écrire le bloc, puis le stockage contrôle la continuité des ensembles de validateurs. Un bloc certifié ne peut pas être rembobiné.

## Lectures `finalized`
- `finalized` et `safe` désignent le bout certifié, pour les blocs (`eth_getBlockByNumber`) comme pour l'état (`eth_getBalance`, `eth_getTransactionCount`).
- Pour une lecture cohérente, récupérez d'abord la preuve (`nano_finality`), puis interrogez l'état par **numéro ou hash de bloc** de cette preuve. Deux appels successifs à `finalized` peuvent porter sur des hauteurs différentes si un bloc arrive entre les deux.
- Sans BFT, sur une genèse PoS ou PoW simple, `finalized` reste indisponible.

## Preuve versionnée : `nano_finality [hauteur | "finalized"]`
```json
{
  "version": 1, "type": "nano-bft-finality",
  "chainId": "0x…", "genesisHash": "0x…",
  "height": "0x…", "blockHash": "0x…", "parentHash": "0x…", "stateRoot": "0x…",
  "round": "0x0", "validatorSetHash": "0x…",
  "certificate": { "version": 1, "round": "0x0", "votes": ["<vote signé>", "…"] },
  "finalizedHeight": "0x…"
}
```
La preuve ne contient **aucun poids** : `validatorSetHash` sert seulement à contrôler l'ensemble utilisé.

## Vérifier une preuve
- RPC : `nano_verifyFinality [preuve]`.
- Hors ligne, nœud arrêté ou copie de la base : `nano finality-verify <genesis.json> <base> <preuve.json>`. Code de sortie 0 si le bloc est canonique, 2 en cas de conflit.

Le vérificateur prend l'ensemble de validateurs et leurs poids dans le registre que **le nœud local** a lui-même enregistré après le bloc parent, jamais dans la preuve ni dans un RPC distant. Une preuve est rejetée dans chacun de ces cas :
- mauvais `chainId` ou mauvaise genèse (domaine) ;
- ensemble de validateurs ou poids falsifiés ;
- vote d'une autre hauteur ou d'un autre round ;
- hash de bloc qui ne correspond pas aux signatures (mauvais parent) ;
- signature invalide, signataire hors de l'ensemble, ou quorum de deux tiers non atteint ;
- hauteur au-dessus du bout local ;
- `parentHash` ou `stateRoot` différents de l'en-tête certifié.

Le certificat ne signe que `blockHash`. Pour un bloc canonique, `parentHash` et `stateRoot` sont comparés à l'en-tête stocké, qui correspond à ce hash (`headerFieldsVerified: true`). Pour un bloc en conflit, ces champs ne sont pas authentifiés (`headerFieldsVerified: false`) et ne doivent pas être utilisés.

## Redémarrage
- À l'ouverture, le certificat du bout est revérifié contre le registre du parent. Le nœud refuse de démarrer s'il ne correspond pas.
- L'historique complet se vérifie avec `nano audit <genesis.json> <base>`.
- La hauteur finalisée ne peut pas reculer : le stockage refuse de rembobiner sous le bout certifié. Un intégrateur doit tout de même conserver la plus haute preuve qu'il a vue, et s'arrêter si `nano_finality` lui renvoie une hauteur inférieure. C'est le cas par exemple après la restauration d'une sauvegarde plus ancienne.

## Conflit de certificats
Un second bloc certifié à une hauteur déjà finalisée signifie que plus d'un tiers du poids a signé deux blocs différents : la sûreté est rompue. Quand un nœud reçoit un tel bloc avec un certificat valide :
- il enregistre durablement la preuve du conflit (`finality-conflict/v1`), consultable avec `nano_finalityConflict` ;
- toutes les lectures `finalized` et `safe`, ainsi que `nano_finality`, échouent avec `BFT finality halted`, y compris après un redémarrage ;
- la chaîne `latest` continue, mais **aucun crédit automatique ne doit plus s'appuyer sur ce nœud**.

La reprise demande une intervention des opérateurs : identifier les validateurs fautifs à partir des votes conservés, puis décider de la suite. Le nœud n'efface jamais ce verrou lui-même.
