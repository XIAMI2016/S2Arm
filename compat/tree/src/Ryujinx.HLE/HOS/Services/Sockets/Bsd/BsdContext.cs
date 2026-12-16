using Ryujinx.Common.Logging;
using Ryujinx.HLE.HOS.Services.Sockets.Bsd.Types;
using System;
using System.Collections.Concurrent;
using System.Collections.Generic;
using System.Numerics;
using System.Threading;

namespace Ryujinx.HLE.HOS.Services.Sockets.Bsd
{
    class BsdContext : IDisposable
    {
        private static readonly ConcurrentDictionary<ulong, BsdContext> _registry = new();

        internal static void S2AReset()
        {
            foreach (ulong pid in _registry.Keys) DeleteContext(pid);
        }

        private readonly Lock _lock = new();

        private readonly List<IFileDescriptor> _fds;

        // S2Arm: which descriptor table a command used (D-DNEF / D-KQSX: a game's setsockopt right after its only socket() got EBADF —
        //   the fd was not in the table the command looked in, and the log could not tell a wrong fd from a different table)
        private static int _nextId;
        public int Id { get; }
        public ulong Pid { get; }

        private BsdContext(ulong pid)
        {
            _fds = [];
            Id = Interlocked.Increment(ref _nextId);
            Pid = pid;
        }

        public ISocket RetrieveSocket(int socketFd)
        {
            IFileDescriptor file = RetrieveFileDescriptor(socketFd);

            if (file is ISocket socket)
            {
                return socket;
            }

            int count;

            lock (_lock)
            {
                count = _fds.Count;
            }

            Logger.Warning?.Print(LogClass.ServiceBsd, $"bsd fd {socketFd} not a socket in table #{Id} (pid {Pid}, {count} slots): {(file == null ? "empty" : file.GetType().Name)}");

            return null;
        }

        public IFileDescriptor RetrieveFileDescriptor(int fd)
        {
            lock (_lock)
            {
                if (fd >= 0 && _fds.Count > fd)
                {
                    return _fds[fd];
                }
            }

            return null;
        }

        public List<IFileDescriptor> RetrieveFileDescriptorsFromMask(ReadOnlySpan<byte> mask, int fdLimit = int.MaxValue)
        {
            List<IFileDescriptor> fds = [];

            // select's nfds is exclusive. A partial last byte must not inspect higher descriptors.
            // This form avoids overflow for int.MaxValue and preserves existing callers' default.
            int bytesToScan = fdLimit <= 0 ? 0 : Math.Min(mask.Length, (fdLimit - 1) / 8 + 1);

            for (int i = 0; i < bytesToScan; i++)
            {
                byte current = mask[i];

                while (current != 0)
                {
                    int bit = BitOperations.TrailingZeroCount(current);
                    current &= (byte)~(1 << bit);
                    int fd = i * 8 + bit;

                    if (fd >= fdLimit)
                    {
                        break;
                    }

                    fds.Add(RetrieveFileDescriptor(fd));
                }
            }

            return fds;
        }

        public int RegisterFileDescriptor(IFileDescriptor file)
        {
            lock (_lock)
            {
                for (int fd = 0; fd < _fds.Count; fd++)
                {
                    if (_fds[fd] == null)
                    {
                        _fds[fd] = file;

                        return fd;
                    }
                }

                _fds.Add(file);

                return _fds.Count - 1;
            }
        }

        public void BuildMask(List<IFileDescriptor> fds, Span<byte> mask)
        {
            foreach (IFileDescriptor descriptor in fds)
            {
                int fd = _fds.IndexOf(descriptor);

                mask[fd >> 3] |= (byte)(1 << (fd & 7));
            }
        }

        public int DuplicateFileDescriptor(int fd)
        {
            IFileDescriptor oldFile = RetrieveFileDescriptor(fd);

            if (oldFile != null)
            {
                lock (_lock)
                {
                    oldFile.Refcount++;

                    return RegisterFileDescriptor(oldFile);
                }
            }

            return -1;
        }

        public bool CloseFileDescriptor(int fd)
        {
            IFileDescriptor file = RetrieveFileDescriptor(fd);

            if (file != null)
            {
                file.Refcount--;

                if (file.Refcount <= 0)
                {
                    file.Dispose();
                }

                lock (_lock)
                {
                    _fds[fd] = null;
                }

                return true;
            }

            return false;
        }

        public LinuxError ShutdownAllSockets(BsdSocketShutdownFlags how)
        {
            lock (_lock)
            {
                foreach (IFileDescriptor file in _fds)
                {
                    if (file is ISocket socket)
                    {
                        LinuxError errno = socket.Shutdown(how);

                        if (errno != LinuxError.SUCCESS)
                        {
                            return errno;
                        }
                    }
                }
            }

            return LinuxError.SUCCESS;
        }

        public void Dispose()
        {
            int count;

            lock (_lock)
            {
                count = _fds.Count;
            }

            for (int fd = 0; fd < count; fd++) {
                CloseFileDescriptor(fd);
            }
        }

        public static BsdContext GetOrRegister(ulong processId)
        {
            BsdContext context = GetContext(processId);

            if (context == null)
            {
                context = new BsdContext(processId);

                _registry.TryAdd(processId, context);

                Logger.Info?.Print(LogClass.ServiceBsd, $"bsd descriptor table #{context.Id} created for pid {processId}");
            }

            return context;
        }

        public static BsdContext GetContext(ulong processId)
        {
            return _registry.GetValueOrDefault(processId);
        }

        public static void DeleteContext(ulong processId)
        {
            if (_registry.Remove(processId, out BsdContext context))
            {
                Logger.Info?.Print(LogClass.ServiceBsd, $"bsd descriptor table #{context.Id} (pid {processId}) removed");
                context.Dispose();
            }
        }
    }
}
