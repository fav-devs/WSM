#pragma once
// Linux errno numbers. FUSE carries these on the wire (negated), and the client uses the same numbering for its own
// transport errors, so the value means the same on Windows (whose C runtime numbers differ: ENOTCONN is 126 there and
// ESTALE does not exist) and in the Linux tests.
namespace wsm::macfs::lx {
constexpr int PERM = 1, NOENT = 2, IO = 5, BIG = 7, BADF = 9, AGAIN = 11, NOMEM = 12, ACCES = 13, BUSY = 16, EXIST = 17,
              XDEV = 18, NOTDIR = 20, ISDIR = 21, INVAL = 22, FBIG = 27, NOSPC = 28, ROFS = 30, MLINK = 31, RANGE = 34,
              NAMETOOLONG = 36, NOSYS = 38, NOTEMPTY = 39, LOOP = 40, NODATA = 61, NOTSUP = 95, NOTCONN = 107,
              TIMEDOUT = 110, STALE = 116, DQUOT = 122, CANCELED = 125;
}  // namespace wsm::macfs::lx
