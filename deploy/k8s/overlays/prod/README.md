# CGS Production Kustomize Overlay (Strict mTLS)

This overlay hardens `deploy/k8s/base/` for production clusters:

1. **Strict Mutual TLS (`verify_peer: true`, fail-closed startup)**:
   All five services (`auth`, `gateway`, `game`, `lobby`, `dbproxy`) mount
   `/etc/cgs/tls/{ca.crt,tls.crt,tls.key}` and set
   `rpc.tls.auto_generate_self_signed: false` alongside `rpc.tls.verify_peer: true`.
   Missing certificates or peer certificates signed by untrusted CAs fail closed.

2. **Shared Auth Database Persistence**:
   Configures `auth` to connect to PostgreSQL via `${CGS_DB_CONNECTION_STRING}` so
   multi-replica `auth` pods share `cgs_users`, `cgs_auth_refresh_tokens`, and
   `cgs_revoked_tokens`.

3. **No Embedded Placeholder Secrets**:
   Deletes the development `Secret/cgs-secrets` manifest so rendered output never
   contains `change-me-in-production` or `cgs_dev`.

## Prerequisites Before Deploying

1. Provision `Secret/cgs-secrets` in `cgs-system` using External Secrets Operator
   or SealedSecrets with keys:
   - `jwt-signing-key`
   - `db-password`
   - `db-connection-string`
2. Provision `Secret/cgs-cluster-ca` (`ca.crt`) and per-service cert-manager
   `Certificate` secrets:
   - `cgs-auth-tls` (`DNS: auth.cgs-system.svc.cluster.local`)
   - `cgs-gateway-tls` (`DNS: gateway.cgs-system.svc.cluster.local`)
   - `cgs-game-tls` (`DNS: *.game.cgs-system.svc.cluster.local`, `DNS: game.cgs-system.svc.cluster.local`)
   - `cgs-lobby-tls` (`DNS: lobby.cgs-system.svc.cluster.local`)
   - `cgs-dbproxy-tls` (`DNS: dbproxy.cgs-system.svc.cluster.local`)
3. Set pod `securityContext.fsGroup` if running restricted non-root UIDs so the `cgs`
   user can read `0440` projected TLS secrets.

## Render & Apply

```bash
kubectl kustomize deploy/k8s/overlays/prod
kubectl apply -k deploy/k8s/overlays/prod
```
