"""
Create a copy of src/kernel_win whose poller detects duplicate IOCP
completions instead of crashing on them.

A finished operation is never freed: its buffers are released and the
struct is marked. A completion packet that arrives for a marked operation,
or one whose OVERLAPPED is still incomplete, is reported on stderr with a
"DUPCHECK:" prefix and ignored.

Usage: make_dupcheck.py <kernel_win directory> <output directory>
"""

import os
import shutil
import sys


def replace_once(text, old, new):
    if text.count(old) != 1:
        sys.exit("make_dupcheck.py: pattern not found exactly once:\n" + old)

    return text.replace(old, new)


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)

    src, dst = sys.argv[1], sys.argv[2]
    if os.path.exists(dst):
        shutil.rmtree(dst)

    shutil.copytree(src, dst)
    path = os.path.join(dst, "poller.c")
    with open(path) as f:
        s = f.read()

    s = replace_once(s, "#include <openssl/err.h>\n",
                     "#include <openssl/err.h>\n#include <stdio.h>\n")

    s = replace_once(s, """	free(op->buf);
	free(op->accept_buf);
	free(op);
}""", """	free(op->buf);
	free(op->accept_buf);
	/* DUPCHECK: keep the OVERLAPPED alive and mark it finished. */
	op->buf = NULL;
	op->accept_buf = NULL;
	op->accept_sock = INVALID_SOCKET;
	op->node = NULL;
	op->detached = 0;
	op->type = -1;
}""")

    s = replace_once(s, """	ok = WSAGetOverlappedResult(op->sock, &op->ov, &bytes, FALSE, &flags);
	if (!ok)
		err = __wsa_to_errno((int)WSAGetLastError());
""", """	if (op->type == -1)
	{
		fprintf(stderr, "DUPCHECK: duplicate completion for a finished "
				"operation %p\\n", (void *)op);
		return;
	}

	ok = WSAGetOverlappedResult(op->sock, &op->ov, &bytes, FALSE, &flags);
	if (!ok)
	{
		int wsa_err = (int)WSAGetLastError();

		if (wsa_err == WSA_IO_INCOMPLETE)
		{
			fprintf(stderr, "DUPCHECK: completion for an incomplete "
					"operation %p type %d\\n", (void *)op, type);
			return;
		}

		err = __wsa_to_errno(wsa_err);
	}
""")

    with open(path, "w") as f:
        f.write(s)


if __name__ == "__main__":
    main()
