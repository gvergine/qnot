# Glossary

agent
: The process `qnot-agent`, which executes the requests of one client node as one local
  user.

block
: A part of a message, at most 16 KiB. `qnotd` chooses after each block what to send next.

CA
: The certificate authority: a key that signs the certificates of all nodes, and its own
  certificate, which all nodes know.

certificate
: A file with the name and the public key of a node, signed by the CA.

client node
: The node of the program that makes a request. Each node can be client node and serving
  node at the same time.

handle
: The number of an open file between two nodes. It is valid for the client node that opened
  the file.

handshake
: The first messages of a session, with which two nodes check the certificates and agree on
  keys.

local user
: The user of the serving node with whose rights a request is executed. The `map` lines of
  its configuration file determine this user.

lost
: A node is lost if it was not heard for three seconds, stopped, or if its connection broke.

message
: A request or a reply between two nodes, at most 1 MiB.

node
: A computer or virtual machine with QNX 8 that runs `qnotd`. Its name is the host name, or
  that of the option `-n`.

resource manager
: A QNX process that owns a path and answers the messages of `open()`, `read()`,
  `devctl()` and others. Drivers and file systems are resource managers. `qnotd` is the one of
  `/net`.

revoked
: A revoked certificate is in a list of the CA (CRL). Nodes that have this list refuse it.

security policy
: The rules of QNX that give types to processes and say what each type may do. It is made
  with `secpolcompile`.

server
: The process that owns a file or device, usually a resource manager.

serving node
: The node that owns the file and executes the request.

session
: The time from the appearance of a node to its loss. Open files are valid in one session
  only.

transport module
: The library that finds nodes and carries blocks, `qnot-tcp.so` or `qnot-sctp.so`.
