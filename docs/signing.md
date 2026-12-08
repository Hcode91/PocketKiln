# Signing

PocketKiln APKs are signed with one of two keys.

- **Release key (private).** Official builds from this repository's GitHub Actions are signed with it. It
  lives only in two repository secrets:
  - `POCKETKILN_KEYSTORE_B64`: the PKCS12 keystore, base64-encoded
  - `POCKETKILN_KEYSTORE_PASSWORD`: its password (the key inside, alias `pocketkiln`, uses the same one)

  The workflow step "Use the release signing key if set" writes the keystore to a temporary file for the
  build and deletes it afterwards.

- **Public test key** (`app/debug.keystore`, password `android`). Used when the secrets aren't there: forks,
  pull requests from forks, and local builds. The build log then shows a warning. A build signed with one
  key won't install over a build signed with the other; uninstall first.

If the release key is ever lost, people with an official build installed can't update without
uninstalling, so keep a backup of the keystore and password somewhere private.
