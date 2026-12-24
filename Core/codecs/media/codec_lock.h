//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Static lock and publication of a counter, for the loader and the registry of codecs: they run on
//  the first use of a codec, by any thread, and there is no moment before it to initialize a mutex.
//  Not recursive.

#pragma once
#ifdef _WIN32
  #include <windows.h>
  typedef SRWLOCK CodecLock;
  #define CODEC_LOCK_INIT SRWLOCK_INIT
  static __inline void codec_lock(CodecLock* l)   { AcquireSRWLockExclusive(l); }
  static __inline void codec_unlock(CodecLock* l) { ReleaseSRWLockExclusive(l); }
  #define CODEC_READ(v)       InterlockedCompareExchange((volatile LONG*)&(v), 0, 0)
  #define CODEC_PUBLISH(v, x) InterlockedExchange((volatile LONG*)&(v), (LONG)(x))
#else
  #include <pthread.h>
  typedef pthread_mutex_t CodecLock;
  #define CODEC_LOCK_INIT PTHREAD_MUTEX_INITIALIZER
  static inline void codec_lock(CodecLock* l)   { pthread_mutex_lock(l); }
  static inline void codec_unlock(CodecLock* l) { pthread_mutex_unlock(l); }
  #define CODEC_READ(v)       __atomic_load_n(&(v), __ATOMIC_ACQUIRE)
  #define CODEC_PUBLISH(v, x) __atomic_store_n(&(v), (x), __ATOMIC_RELEASE)
#endif
