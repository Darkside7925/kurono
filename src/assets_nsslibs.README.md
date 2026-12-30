# assets_nsslibs.tar

Libraries Firefox dlopens that the 140.11 package lacks. Unpacked into /apps/firefox/lib
at launch, only where the installed Firefox has no file of that name.

| file | version | licence |
| --- | --- | --- |
| libsqlite3.so.0 | musl build | public domain |
| libsoftokn3.so, libfreebl3.so, libfreeblpriv3.so, libnssckbi.so | NSS 3.114, Alpine musl build | MPL-2.0 |

sha256:

```
abf00c72396d34dd70d5f1bae7ec8c6ea55e7c348f82e5230a60011076dbe275  libfreebl3.so
4417e680fa607bb61d1c84357a81355fbf81ad20459b2c329cde397c6b3e304f  libfreeblpriv3.so
d453da124e05bdc9c197db180673290607f05370f4d7370c48bb0813760f8334  libnssckbi.so
6c0d2ab0d7e9c2552431ff84258240cbff1cd5305079863ff6de6123ea2e93d9  libsoftokn3.so
2646aa3176b3ccd33e8f60bd1871ce95cd28ea54ce4fe481f41f07c3db57e4a7  libsqlite3.so.0
```
