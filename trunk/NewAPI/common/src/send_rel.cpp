/**
 * @file send_rel.cpp
 * @brief TCP 发送方可靠消息仓：落地文件（WAL）+ 落文件线程实现
 *
 * 发送线程公布下一条待发送的位置后，落文件线程才能回收前面的记录。
 * 冻结期间文件继续写入，保留队首供重传。
 * 文件写入失败则停写，之后写线程仍处理队列，解冻后释放先前保留的空间。
 */

#include "send_rel.h"
#include <dirent.h>
#include <sys/stat.h>
#include <cerrno>

namespace lb_common
{
  static constexpr int32 SR_WRITE_STOPPED = -2;

  static int32 sr_write(const void *buf, int32 len, int fd)
  {
    const char *p = static_cast<const char *>(buf);
    int32 left = len;
    while (left > 0)
    {
      ssize_t n = ::write(fd, p, left);
      if (n < 0 && errno == EINTR)
        continue;
      if (n <= 0)
      {
        return left == len ? LBERR_OBJ_WRITE_FAIL : LBERR_OBJ_WRITE_PART;
      }
      p += n;
      left -= (int32)n;
    }
    return len;
  }

  // 已从文件长度确认这段字节存在；系统读失败不能解释成崩溃留下的坏尾。
  static bool sr_read_at(int32 fd, void *buf, size_t size, int64 off)
  {
    char *dst = static_cast<char *>(buf);
    while (size > 0)
    {
      ssize_t n = pread(fd, dst, size, off);
      if (n < 0 && errno == EINTR)
        continue;
      if (n <= 0)
        return false;
      size -= n;
      dst += n;
      off += n;
    }
    return true;
  }

  static bool sr_valid_file_head(const send_rel_file_head &h)
  {
    return h.seqno > 0 && h.msg_len > 0 && h.msg_len <= SEND_REL_MAX_MSG_LEN &&
           h.mem_len == ALIGN_UP((int64)h.msg_len, 8);
  }

  // 检查 off 处的记录：1 为完整记录，0 为坏尾，负值为读盘失败。
  static int sr_recover_record(int32 fd, int64 size, int64 off, send_rel_file_head &h)
  {
    const int64 head_size = sizeof(h);
    if (size - off < head_size)
      return 0;
    if (!sr_read_at(fd, &h, sizeof(h), off))
      return -1;
    if (!sr_valid_file_head(h))
      return 0;
    const int64 available = size - off - head_size;
    if (available < h.mem_len)
      return 0;
    return 1;
  }

  // ===================== send_rel_file =====================

  static_assert(SEND_REL_FILE_MAX_LINE % SEND_REL_INDEX_BAT_NUM == 0,
                "data files must end on a full index batch");

  static int64 sr_next_seqno(int64 seqno)
  {
    return seqno == INT64_MAX ? -1 : seqno + 1;
  }

  send_rel_file::send_rel_file()
      : cur_file_no(1), cur_line(0), buf_used(0), data_fd(-1), write_seqno(0), next_seqno(0),
        write_anchor_seqno(0), write_anchor_num(0), write_anchor_memsize(0), write_anchor_fileoff(0),
        anchor_fd(-1), anchor_start(0), anchor_num(0)
  {
    std::memset(prename, 0, sizeof(prename));
  }

  send_rel_file::~send_rel_file() { close(); }

  void send_rel_file::reset_files()
  {
    if (data_fd >= 0)
      ::close(data_fd);
    if (anchor_fd >= 0)
      ::close(anchor_fd);
    data_fd = anchor_fd = -1;
    write_seqno = next_seqno = write_anchor_seqno = write_anchor_fileoff = 0;
    buf_used = cur_line = write_anchor_num = write_anchor_memsize = 0;
    anchor_start = anchor_num = 0;
    cur_file_no = 1;
    std::memset(prename, 0, sizeof(prename));
  }

  void send_rel_file::close()
  {
    if (data_fd >= 0)
      flush_all();
    reset_files();
  }

  void send_rel_file::stop_writing(int32 errcode)
  {
    int32 tno = errno;
    if (data_fd >= 0)
      ::close(data_fd);
    if (anchor_fd >= 0)
      ::close(anchor_fd);
    data_fd = SR_WRITE_STOPPED;
    anchor_fd = -1;
    fprintf(stderr, "send_rel: stop writing ,cur_file=%s_%d, cur_line=%d,buf_cache=%d, write_seqno=%lld, next_seqno=%lld, write_anchor_seqno=%lld,write_anchor_num=%d, write_anchor_fileoff=%lld, errcode=%d, os_errno=%d, os_err_msg=%s\n",
            prename, cur_file_no, cur_line,
            buf_used, write_seqno, next_seqno,
            write_anchor_seqno, write_anchor_num, write_anchor_fileoff,
            errcode, tno, tno ? strerror(tno) : "write returned zero");
    buf_used = 0;
  }

  int32 send_rel_file::open_data(int32 file_no, int32 file_flag)
  {
    char name[sizeof(prename) + 32];
    std::memset(name, 0, sizeof(name));
    snprintf(name, sizeof(name), "%s_%d.dat", prename, file_no);
    int32 flags = O_RDWR;
    if (file_flag == 1)
    {
      flags |= O_CREAT;
    }
    else if (file_flag == 2)
    {
      flags = O_RDONLY;
    }
    return ::open(name, flags, 0644);
  }

  int32 send_rel_file::flush_data_buf()
  {
    if (buf_used == 0)
      return 0;
    if (data_fd < 0)
      return LBERR_OBJ_STATE_LIMIT;
    int32 rc = sr_write(write_buf, buf_used, data_fd);
    if (rc < 0)
    {
      stop_writing(rc);
      return rc;
    }
    atomic_store64(&write_seqno, write_anchor_seqno + (write_anchor_num - 1));
    buf_used = 0;
    return 0;
  }

  int32 send_rel_file::flush_anchor()
  {
    if (write_anchor_num != SEND_REL_INDEX_BAT_NUM)
      return 0;
    if (anchor_fd < 0)
      return LBERR_OBJ_STATE_LIMIT;
    const send_rel_anchor an = {write_anchor_seqno, write_anchor_memsize, cur_file_no, write_anchor_fileoff};
    int32 rc = sr_write(reinterpret_cast<const char *>(&an), sizeof(an), anchor_fd);
    if (rc < 0)
    {
      stop_writing(rc);
      return rc;
    }
    anchor_lock.lock();
    anchors[(anchor_start + anchor_num) % SEND_REL_INDEX_CACHE_MAX] = an;
    if (anchor_num == SEND_REL_INDEX_CACHE_MAX)
      anchor_start = (anchor_start + 1) % SEND_REL_INDEX_CACHE_MAX;
    else
      ++anchor_num;
    write_anchor_seqno = next_seqno;
    write_anchor_fileoff += write_anchor_memsize;
    write_anchor_num = write_anchor_memsize = 0;
    anchor_lock.unlock();
    return 0;
  }

  int32 send_rel_file::flush_all()
  {
    if (data_fd < 0)
      return LBERR_OBJ_STATE_LIMIT;
    int32 rc = flush_data_buf();
    return rc < 0 ? rc : flush_anchor();
  }

  int32 send_rel_file::write_data(char *pdata, int32 data_len, int64 seqno)
  {
    if (data_fd < 0)
      return LBERR_OBJ_STATE_LIMIT;
    if (!pdata || data_len <= 0 || seqno <= 0 || data_len > SEND_REL_MAX_MSG_LEN)
      return LBERR_ARGV_WRONG;

    // next_seqno 挡住写入失败后的写入
    // write_data 返回错误，外部直接认为写入失败，不重试。
    if (seqno > next_seqno)
      return LBERR_OBJ_STATE_LIMIT;
    if (seqno < next_seqno)
      return 0; // 表示不用写

    if (write_anchor_num == SEND_REL_INDEX_BAT_NUM)
    {
      const int32 rc = flush_all();
      if (rc < 0)
        return rc;
    }

    if (cur_line == SEND_REL_FILE_MAX_LINE)
    {
      if (cur_file_no == INT32_MAX)
      {
        stop_writing(LBERR_OBJ_NUM_LIMIT);
        return LBERR_OBJ_NUM_LIMIT;
      }
      int next_fd = open_data(cur_file_no + 1, 1);
      if (next_fd < 0)
      {
        stop_writing(next_fd);
        return LBERR_OBJ_OPEN_FAIL;
      }

      ::close(data_fd);
      data_fd = next_fd;
      anchor_lock.lock();
      ++cur_file_no;
      write_anchor_fileoff = 0;
      anchor_lock.unlock();
      cur_line = 0;
    }

    const int64 padded = ALIGN_UP((int64)data_len, 8);
    const send_rel_file_head h = {seqno, data_len, (int32)padded};
    const int32 bytes = (int32)sizeof(h) + h.mem_len;

    int32 result = 0;
    if (buf_used && bytes > SEND_REL_FILE_WRITE_BAT - buf_used)
    {
      int32 rc = flush_data_buf();
      if (rc < 0)
        return rc;
      result = 1;
    }
    const bool direct = bytes > SEND_REL_FILE_WRITE_BAT;
    if (!direct)
    {
      char *record = write_buf + buf_used;
      memcpy(record, &h, sizeof(h));
      memcpy(record + sizeof(h), pdata, data_len);
      memset(record + sizeof(h) + data_len, 0, h.mem_len - data_len);
      buf_used += bytes;
    }
    else
    {
      int32 rc = sr_write(&h, sizeof(h), data_fd);
      if (rc > 0)
      {
        rc = sr_write(pdata, data_len, data_fd);
        if (rc > 0)
        {
          const char pad[8] = {};
          rc = sr_write(pad, h.mem_len - data_len, data_fd);
        }
      }
      if (rc < 0)
      {
        stop_writing(rc);
        return rc;
      }
      result = 1;
    }

    ++cur_line;
    next_seqno = sr_next_seqno(seqno);

    anchor_lock.lock();
    ++write_anchor_num;
    write_anchor_memsize += bytes;
    if (direct)
      atomic_store64(&write_seqno, seqno);
    anchor_lock.unlock();

    if (buf_used >= SEND_REL_FILE_WRITE_BAT || write_anchor_num == SEND_REL_INDEX_BAT_NUM)
    {
      int32 rc = flush_all();
      return rc < 0 ? rc : 1;
    }
    return result;
  }

  int32 send_rel_file::init_file(const char *file_path, const char *file_prename,
                                 int32 is_continue)
  {
    // 全状态复位（close 后可重入再 init_file）
    close();
    if (unlikely(NULL == file_path || NULL == file_prename))
      return LBERR_ARGV_WRONG;
    if (unlikely((int32)strlen(file_path) >= SEND_REL_FILE_PATH_LEN ||
                 (int32)strlen(file_prename) >= SEND_REL_FILE_NAME_LEN))
      return LBERR_ARGV_WRONG;
    memset(prename, 0, sizeof(prename));
    snprintf(prename, sizeof(prename) - 1, "%s/%s", file_path, file_prename);

    // WAL 目录不存在则建（单层；嵌套目录归调用方）
    if (unlikely(mkdir(file_path, 0755) != 0 && EEXIST != errno))
      return LBERR_OBJ_STATE_LIMIT;

    if (is_continue == 0)
    {
      // 落地目录由本仓独占。保留目录本身，清掉上次留下的全部文件。
      DIR *dir = opendir(file_path);
      if (!dir)
        return LBERR_OBJ_OPEN_FAIL;
      int32 rc = 0;
      for (;;)
      {
        errno = 0;
        dirent *entry = readdir(dir);
        if (!entry)
        {
          if (errno)
            rc = LBERR_OBJ_READ_FAIL;
          break;
        }
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
          continue;
        if (unlinkat(dirfd(dir), entry->d_name, 0) != 0 && errno != ENOENT)
        {
          rc = LBERR_OBJ_WRITE_FAIL;
          break;
        }
      }
      closedir(dir);
      if (rc < 0)
        return rc;
    }

    // 打开（不存在则建）索引锚点文件
    char aname[SEND_REL_FILE_PATH_LEN + SEND_REL_FILE_NAME_LEN + 32];
    memset(aname, 0, sizeof(aname));
    snprintf(aname, sizeof(aname), "%s.idx", prename);
    anchor_fd = ::open(aname, O_RDWR | O_CREAT, 0644);
    if (unlikely(anchor_fd < 0))
      return LBERR_OBJ_OPEN_FAIL;

    const int64 anchor_size = sizeof(send_rel_anchor);
    int64 idx_size = lseek(anchor_fd, 0, SEEK_END);
    if (unlikely(idx_size < 0))
    {
      reset_files();
      return LBERR_ATTR_GET_FAIL;
    }
    int64 idx_num = idx_size / anchor_size;
    if (idx_num > INT64_MAX / SEND_REL_INDEX_BAT_NUM)
    {
      reset_files();
      return LBERR_OBJ_READ_PART;
    }
    if (unlikely(idx_size > idx_num * anchor_size))
    {
      if (lseek(anchor_fd, idx_num * anchor_size, SEEK_SET) < 0)
      {
        reset_files();
        return LBERR_ATTR_SET_FAIL;
      }
    }

    int64 idx_from = 0;
    int64 read_idx_num = 0;
    if (idx_num > SEND_REL_INDEX_CACHE_MAX)
    {
      idx_from = (idx_num - SEND_REL_INDEX_CACHE_MAX);
      read_idx_num = SEND_REL_INDEX_CACHE_MAX;
    }
    else
    {
      idx_from = 0;
      read_idx_num = idx_num;
    }

    int64 max_seqno = 0;
    int64 max_file_lastoff = 0;
    int32 max_fileno = 1;
    int32 max_file_line = 0;
    if (read_idx_num > 0)
    {
      if (!sr_read_at(anchor_fd, &anchors[0], read_idx_num * anchor_size,
                      idx_from * anchor_size))
      {
        ::close(anchor_fd);
        anchor_fd = -1;
        data_fd = -1;
        return LBERR_OBJ_READ_FAIL;
      }

      const send_rel_anchor &an_end = anchors[read_idx_num - 1];
      max_fileno = an_end.file_no;
      max_file_line = 0;
      for (int64 i = 0; i < read_idx_num; i++)
      {
        const send_rel_anchor &an = anchors[i];
        const int64 min_mem_size = SEND_REL_INDEX_BAT_NUM * (int64)sizeof(send_rel_file_head);
        bool ok = (an.seqno == (idx_from + i) * SEND_REL_INDEX_BAT_NUM + 1 &&
                   an.mem_size > min_mem_size &&
                   an.file_no == (an.seqno - 1) / SEND_REL_FILE_MAX_LINE + 1 && an.file_off >= 0 &&
                   an.file_off <= INT64_MAX - an.mem_size);
        if (!ok)
        {
          ::close(anchor_fd);
          anchor_fd = -1;
          data_fd = -1;
          return LBERR_OBJ_READ_PART;
        }
        if (an.file_no == max_fileno)
        {
          max_file_line += SEND_REL_INDEX_BAT_NUM;
        }
      }
      max_seqno = an_end.seqno + (SEND_REL_INDEX_BAT_NUM - 1);
      max_file_lastoff = an_end.file_off + an_end.mem_size;
    }

    bool tmp_fulled = false;
    if (max_file_line == SEND_REL_FILE_MAX_LINE)
    {
      if (max_fileno == INT32_MAX)
      {
        reset_files();
        return LBERR_OBJ_STATE_LIMIT;
      }
      max_fileno++;
      max_file_lastoff = 0;
      max_file_line = 0;
      tmp_fulled = true;
    }

    data_fd = open_data(max_fileno, idx_num == 0 || tmp_fulled);
    if (data_fd < 0)
    {
      reset_files();
      return LBERR_OBJ_OPEN_FAIL;
    }

    int64 max_file_size = lseek(data_fd, 0, SEEK_END);
    if (max_file_size < 0)
    {
      ::close(anchor_fd);
      ::close(data_fd);
      anchor_fd = -1;
      data_fd = -1;
      return LBERR_OBJ_OPEN_FAIL;
    }

    // 从读数据文件，找到最后一条有效消息的末尾，构建未写入的索引
    send_rel_anchor recover_an;
    recover_an.seqno = 0;            ///< 批首 seqno（定位键）
    recover_an.mem_size = 0;         ///< 批内写入文件的总大小，8字节对齐
    recover_an.file_no = max_fileno; ///< 批所在文件编号
    recover_an.file_off = max_file_lastoff;
    int32 recover_line_num = 0;

    int64 max_file_endoff = max_file_lastoff;
    while (max_file_size - max_file_endoff > (int64)sizeof(send_rel_file_head))
    {
      send_rel_file_head tread_head;
      int32 rc = sr_recover_record(data_fd, max_file_size, max_file_endoff, tread_head);
      if (1 == rc)
      {
        if (recover_line_num == SEND_REL_INDEX_BAT_NUM ||
            tread_head.seqno != sr_next_seqno(max_seqno))
        {
          reset_files();
          return LBERR_OBJ_STATE_LIMIT;
        }
        max_seqno = tread_head.seqno;
        if (recover_an.seqno == 0)
        {
          recover_an.seqno = tread_head.seqno;
        }
        recover_an.mem_size += tread_head.mem_len + sizeof(send_rel_file_head);
        recover_line_num++;
        max_file_endoff += tread_head.mem_len + sizeof(send_rel_file_head);
      }
      else if (rc < 0)
      {
        ::close(anchor_fd);
        ::close(data_fd);
        anchor_fd = -1;
        data_fd = -1;
        return LBERR_OBJ_READ_FAIL;
      }
      else
      {
        break;
      }
    }

    if (max_file_endoff < max_file_size && ::ftruncate(data_fd, max_file_endoff) < 0)
    {
      ::close(anchor_fd);
      ::close(data_fd);
      anchor_fd = -1;
      data_fd = -1;
      return LBERR_OBJ_WRITE_FAIL;
    }
    int64 tmp_size = lseek(data_fd, 0, SEEK_END);
    if (tmp_size != max_file_endoff)
    {
      ::close(anchor_fd);
      ::close(data_fd);
      anchor_fd = -1;
      data_fd = -1;
      return LBERR_OBJ_WRITE_FAIL;
    }

    cur_file_no = max_fileno;
    cur_line = max_file_line + recover_line_num;
    buf_used = 0;
    atomic_store64(&write_seqno, max_seqno);
    next_seqno = sr_next_seqno(max_seqno);
    write_anchor_seqno = recover_an.seqno ? recover_an.seqno : next_seqno;
    memset(write_buf, 0, SEND_REL_FILE_WRITE_BAT);
    write_anchor_num = recover_line_num;
    write_anchor_memsize = recover_an.mem_size;
    write_anchor_fileoff = max_file_lastoff;
    anchor_lock.init();
    anchor_start = 0;
    anchor_num = read_idx_num;

    if (write_anchor_num == SEND_REL_INDEX_BAT_NUM)
    {
      int32 rc = flush_anchor();
      if (rc < 0 && data_fd != SR_WRITE_STOPPED)
      {
        reset_files();
        return rc;
      }
    }

    return 0;
  }

  int32 send_rel_file::read_data(send_rel_file_reader &o_reader, int64 start_seqno, int32 max_msglen)
  {
    o_reader.read_len = 0;
    if (start_seqno < 1 || max_msglen <= 0 || max_msglen > (int32)sizeof(o_reader.buf))
      return LBERR_ARGV_WRONG;

    const bool resume = o_reader.read_fd >= 0 && o_reader.pos.file_no > 0 &&
                        start_seqno - 1 == o_reader.read_max_seqno;
    bool read_index = false;

    anchor_lock.lock();
    const int32 current_file = cur_file_no;
    // write_seqno 可从文件中的读，挡住写入失败后的读取
    const int64 durable = atomic_load64(&write_seqno);

    send_rel_anchor an = {};
    if (!resume && start_seqno <= durable)
    {
      if (write_anchor_num && start_seqno >= write_anchor_seqno)
        an = {write_anchor_seqno, write_anchor_memsize, cur_file_no, write_anchor_fileoff};
      else if (anchor_num)
      {
        const int64 oldest = anchors[anchor_start].seqno;
        if (start_seqno >= oldest)
        {
          const int64 n = (start_seqno - oldest) / SEND_REL_INDEX_BAT_NUM;
          if (n < anchor_num)
            an = anchors[(anchor_start + n) % SEND_REL_INDEX_CACHE_MAX];
        }
        else
          read_index = true;
      }
    }
    anchor_lock.unlock();

    // write_seqno 挡住写入失败后的读取
    if (start_seqno > durable)
      return 0; // 不在文件中

    // 在文件中而读取失败，读者可重试，也可报错
    // 不在文件中，读者应不再读文件。

    int64 tfile_size = 0;
    int64 tfile_off = 0;
    int64 next_read_seqno = start_seqno;
    if (!resume)
    {
      if (read_index)
      {
        char name[sizeof(prename) + 8];
        memset(name, 0, sizeof(name));
        snprintf(name, sizeof(name), "%s.idx", prename);
        int fd = ::open(name, O_RDONLY);
        if (fd < 0)
          return LBERR_OBJ_OPEN_FAIL;
        const int64 foff = ((start_seqno - 1) / SEND_REL_INDEX_BAT_NUM) * sizeof(send_rel_anchor);
        bool ok = sr_read_at(fd, &an, sizeof(an), foff);
        ::close(fd);
        if (!ok)
          return LBERR_OBJ_READ_FAIL;
      }
      if (an.seqno <= 0 || an.file_no <= 0 ||
          an.file_off < 0 || start_seqno < an.seqno ||
          start_seqno - an.seqno >= SEND_REL_INDEX_BAT_NUM)
        return LBERR_OBJ_NOT_HAVE;

      o_reader.close();
      o_reader.read_fd = open_data(an.file_no, 2);
      if (o_reader.read_fd < 0)
        return LBERR_OBJ_OPEN_FAIL;
      tfile_size = lseek(o_reader.read_fd, 0, SEEK_END);
      if (tfile_size < 0)
        return LBERR_ATTR_GET_FAIL;
      tfile_off = an.file_off;
      o_reader.pos = an;
      o_reader.read_max_seqno = an.seqno - 1;
      o_reader.read_file_off = tfile_off;
    }
    else
    {
      // 续读：当前文件沿用上次的偏移，跨文件从下一文件头开始。
      tfile_off = o_reader.read_file_off;
      const int64 tfileno = (start_seqno - 1) / SEND_REL_FILE_MAX_LINE + 1;
      if (tfileno != o_reader.pos.file_no)
      {
        if (tfileno > current_file)
          return LBERR_OBJ_NOT_HAVE;
        o_reader.close();
        o_reader.read_fd = open_data((int32)tfileno, 2);
        if (o_reader.read_fd < 0)
          return LBERR_OBJ_OPEN_FAIL;
        o_reader.pos.seqno = start_seqno;
        o_reader.pos.file_no = (int32)tfileno;
        o_reader.pos.file_off = 0;
        o_reader.read_file_off = 0;
        tfile_off = 0;
      }
      tfile_size = lseek(o_reader.read_fd, 0, SEEK_END);
      if (tfile_size < 0)
        return LBERR_ATTR_GET_FAIL;
    }

    char tread_buf[SEND_REL_MAX_MSG_LEN + sizeof(send_rel_file_head)];
    int32 filled = 0;
    int64 max_readlen = ALIGN_UP((int64)max_msglen, 8);
    max_readlen += sizeof(send_rel_file_head);

    // 一次只读一个数据文件。块尾不够一条时，从该条的头重新读。
    while (tfile_off < tfile_size)
    {
      int64 tcan_rdlen = tfile_size - tfile_off;
      if (tcan_rdlen > max_readlen)
        tcan_rdlen = max_readlen;
      if (!sr_read_at(o_reader.read_fd, tread_buf, tcan_rdlen, tfile_off))
        return LBERR_OBJ_READ_FAIL;

      int64 tdeal_len = 0;
      while (tcan_rdlen - tdeal_len >= (int64)sizeof(send_rel_file_head))
      {
        send_rel_file_head th;
        memcpy(&th, tread_buf + tdeal_len, sizeof(th));
        if (!sr_valid_file_head(th))
          return LBERR_OBJ_READ_PART;
        const int64 bytes = sizeof(th) + th.mem_len;
        if (bytes > tcan_rdlen - tdeal_len)
          break;
        if (th.seqno == next_read_seqno)
        {
          if (th.msg_len > max_msglen && !filled)
            return LBERR_OBJ_NUM_LIMIT;
          if (filled + th.msg_len > max_msglen)
          {
            o_reader.read_len = filled;
            o_reader.read_max_seqno = next_read_seqno - 1;
            o_reader.read_file_off = tfile_off + tdeal_len;
            return filled;
          }
          memcpy(o_reader.buf + filled, tread_buf + tdeal_len + sizeof(th), th.msg_len);
          filled += th.msg_len;
          if (next_read_seqno == durable)
          {
            o_reader.read_len = filled;
            o_reader.read_max_seqno = next_read_seqno;
            o_reader.read_file_off = tfile_off + tdeal_len + bytes;
            return filled;
          }
          ++next_read_seqno;
        }
        else if (th.seqno >= start_seqno || filled > 0 || resume)
          return LBERR_OBJ_READ_PART;
        tdeal_len += bytes;
      }
      if (tdeal_len == 0)
        return LBERR_OBJ_READ_PART;
      tfile_off += tdeal_len;
    }
    if (filled == 0)
      return 0;
    o_reader.read_len = filled;
    o_reader.read_max_seqno = next_read_seqno - 1;
    o_reader.read_file_off = tfile_off;
    return filled;
  }

  // ===================== send_rel_writer =====================

  send_rel_writer::send_rel_writer()
      : stop_seqno(0), need_stop_cmt(0), que(NULL), attr(NULL),
        wal(NULL), cmt_seqno(1), file_wrpos(0)
  {
  }

  send_rel_writer::~send_rel_writer() { stop(); }

  int32 send_rel_writer::init(que_ccw_buf *pq, send_rel_attr *pattr,
                              send_rel_file *pfile, int32 cpu_id, int32 tpollms)
  {
    if (!pq || !pq->is_inited() || !pattr || !pfile)
      return LBERR_ARGV_WRONG;

    const int64 keepsize = pq->get_size() / 4;

    que = pq;
    attr = pattr;
    wal = pfile;
    stop_seqno = 0;
    stop_lock.init();
    need_stop_cmt = 0;
    keep_size = keepsize;
    int32 rc = init_th(100, cpu_id, tpollms);
    if (rc < 0)
      return rc;

    const int64 durable = pfile->max_write_seqno();
    int64 dur_wrpos = 0;
    int64 cmtpos = pq->get_read_pos();
    int64 cmtno = 0;
    int64 prevseqno = 0;
    int64 pos = cmtpos;
    int64 rd = pos;
    char *data = nullptr;
    int64 sendpos = atomic_load64(&pattr->sender_pos);
    while (rd < sendpos)
    {
      const int64 tr = pq->read_get(data, rd);
      if (unlikely(tr <= 0))
        break;
      pos = tr;
      // 已经落文件的前缀可以回收；已编号、仍只在队列里的消息由写线程补写。
      send_rel_qhead *head = reinterpret_cast<send_rel_qhead *>(data);
      const int64 seq = atomic_load64(&head->seqno);
      if (seq == 0)
      {
        break;
      }
      if (seq == durable)
      {
        dur_wrpos = tr;
        break;
      }
      // seqno 一定正确赋值了,不考虑
      if (prevseqno > 0 && sr_next_seqno(prevseqno) != seq)
      {
        return LBERR_OBJ_READ_PART;
      }
      if (tr < sendpos - keepsize)
      {
        cmtpos = tr;
        cmtno = seq;
      }
      prevseqno = seq;
      rd = pq->next_pos(tr);
    }

    int64 firstno = 0;
    if (pq->read_get(data) > 0)
    {
      firstno = atomic_load64(&reinterpret_cast<send_rel_qhead *>(data)->seqno);
    }
    if (firstno == 0 || (durable == 0 && firstno == 1))
    {
      pos = pq->get_read_pos();
      atomic_store64(&cmt_seqno, 1);
      atomic_store64(&pattr->writer_pos, pos);
      file_wrpos = pos;
      return 0;
    }

    if (cmtno == 0)
    {
      // 发送线程可能刚给队首盖号，还没来得及推进 sender_pos。
      cmtno = atomic_load64(&pattr->seqno);
      if (pq->read_get(data, cmtpos) > 0)
      {
        const int64 first = atomic_load64(&reinterpret_cast<send_rel_qhead *>(data)->seqno);
        if (first > 0)
          cmtno = first;
      }
    }

    pq->read_cmt_pos(cmtpos);
    atomic_store64(&cmt_seqno, cmtno);
    atomic_store64(&pattr->writer_pos, pos);
    file_wrpos = pos;
    if (dur_wrpos == 0 && prevseqno > durable)
    {
      // 落地失败过
      fprintf(stderr, "send_rel: stop writing after restart, file ends at %lld, queue starts at %lld\n",
              (long long)durable, (long long)prevseqno);
      pfile->stop_writing(LBERR_OBJ_INIT_FAIL);
    }

    return 0;
  }

  void send_rel_writer::check_cmt_read()
  {
    char *tpc;
    int64 sendpos = atomic_load64(&attr->sender_pos);
    int64 pos = que->get_read_pos();
    while (pos < sendpos - keep_size)
    {
      int64 rd = que->read_get(tpc, pos);
      if (unlikely(rd == 0))
        break;
      send_rel_qhead *qh = (send_rel_qhead *)tpc;
      int64 s = atomic_load64(&qh->seqno);
      if (unlikely(s == 0 || rd > file_wrpos))
      {
        break;
      }
      atomic_store64(&cmt_seqno, s);
      pos = que->next_pos(rd);
      que->read_cmt_pos(rd);
    }
  }

  int32 send_rel_writer::start()
  {
    if (que && que->is_inited())
    {
      trigger();
      return run();
    }
    return LBERR_OBJ_STATE_LIMIT;
  }

  void send_rel_writer::stop() { join(); }

  void send_rel_writer::stop_cmt()
  {
    // 可能被重复和多线程调用，设置一次就行了
    stop_lock.lock();
    int32 t = atomic_load32(&need_stop_cmt);
    if (t == 0)
    {
      // 先公布请求，再读取落文件线程的确认。与清除旧确认后的屏障配对。
      atomic_store32(&need_stop_cmt, 1);
      atomic_seq_fence();
      trigger();
    }
    stop_lock.unlock();
  }

  int64 send_rel_writer::get_stop_seqno()
  {
    if (0 == atomic_load32(&need_stop_cmt))
      return 0;
    int64 rc = 0;
    stop_lock.lock();
    int32 t = atomic_load32(&need_stop_cmt);
    if (t == 1)
    {
      rc = atomic_load64(&stop_seqno);
    }
    stop_lock.unlock();
    return rc;
  }

  bool send_rel_writer::set_stop_seqno()
  {
    if (0 == atomic_load32(&need_stop_cmt))
      return false;

    stop_lock.lock();
    int32 t = atomic_load32(&need_stop_cmt);
    if (t == 1)
    {
      atomic_store64(&stop_seqno, cmt_seqno);
      stop_lock.unlock();
      return true;
    }
    stop_lock.unlock();
    return false;
  }

  void send_rel_writer::re_cmt()
  {
    // 可能被重复调用
    stop_lock.lock();
    int32 t = atomic_load32(&need_stop_cmt);
    if (t == 1)
    {
      atomic_store64(&stop_seqno, 0);
      atomic_store32(&need_stop_cmt, 0);
      trigger();
    }
    stop_lock.unlock();
  }

  bool send_rel_writer::need_work()
  {
    if (atomic_load64(&attr->writer_pos) < atomic_load64(&attr->sender_pos))
      return true;
    return atomic_load32(&need_stop_cmt) != 0 &&
           atomic_load64(&stop_seqno) == 0;
  }

  void send_rel_writer::do_work()
  {
    bool cmt_flag = true;

    char *tpc;
    int64 pos = attr->writer_pos;
    int64 sendpos = atomic_load64(&attr->sender_pos);
    while (pos < sendpos)
    {
      int64 rd = que->read_get(tpc, pos);
      if (unlikely(rd == 0))
        break;
      send_rel_qhead *qh = (send_rel_qhead *)tpc;
      int64 s = atomic_load64(&qh->seqno);
      if (unlikely(s == 0))
      {
        break;
      }

      int32 rc = wal->write_data(reinterpret_cast<char *>(qh + 1), qh->len, s);
      if (rc != 0)
      {
        file_wrpos = rd;
      }

      // 每次实时检查，以尽快获知需要暂停提交，设置暂停位置
      cmt_flag = !set_stop_seqno();

      // 写入不管落文件的结果，持续推进写入位置
      pos = que->next_pos(rd);
      attr->writer_pos = pos;
      // 持续对等提交读，以尽快腾出空间给写入
      if (likely(cmt_flag))
      {
        if (rd < sendpos - keep_size && rd <= file_wrpos)
        {
          atomic_store64(&cmt_seqno, s);
          que->read_cmt_pos(rd);
        }
      }
    }

    // 写入赶上发送，再做一次检查提交
    cmt_flag = !set_stop_seqno();
    if (likely(cmt_flag))
    {
      check_cmt_read();
    }
  }

  send_rel_sender::send_rel_sender()
      : unrel_que(nullptr), unrel_once_num(6), rel_once_num(10), rel_que(nullptr),
        attr(nullptr), pch(nullptr), op(nullptr), wal(nullptr), pwriter(nullptr),
        resend_start(0), max_msglen(0), read_fail_count(0), reader{}
  {
  }

  send_rel_sender::~send_rel_sender() { close(); }

  int32 send_rel_sender::init(que_ccw_buf *pq_unrel, que_ccw_buf *pq_rel, send_rel_attr *pattr,
                              send_rel_file *pfile, send_rel_writer *pwr, send_rel_op &callbacks,
                              int32 cpu_id, int32 tpollms, int32 message_limit)
  {
    if (!pq_unrel || !pq_rel || !pattr || !pfile || !pwr ||
        !pq_unrel->is_inited() || !pq_rel->is_inited() ||
        message_limit < 1 || message_limit > SEND_REL_MAX_MSG_LEN)
      return LBERR_ARGV_WRONG;

    // 发送者自己恢复自己的位置，恢复 seqno
    pq_rel->read_start(pattr->sender_pos, 1);
    char *pd = NULL;
    int64 rd = pq_rel->read_get(pd, pattr->sender_pos);
    if (rd > 0)
    {
      send_rel_qhead *qh = (send_rel_qhead *)pd;
      if (qh->seqno > 0)
      {
        // 已经发送成功过
        if (qh->seqno == pattr->seqno)
        {
          atomic_fetch_add64(&(pattr->seqno), 1);
        }
        assert(qh->seqno + 1 == pattr->seqno);
        pattr->sender_pos = pq_rel->next_pos(rd);
      }
    }

    int32 rc = init_th(100, cpu_id, tpollms);
    if (rc < 0)
      return rc;
    unrel_que = pq_unrel;
    rel_que = pq_rel;
    attr = pattr;
    wal = pfile;
    pwriter = pwr;
    op = &callbacks;
    max_msglen = message_limit;
    return 0;
  }

  int32 send_rel_sender::start()
  {
    if (attr && rel_que)
    {
      trigger();
      return run();
    }
    return LBERR_OBJ_STATE_LIMIT;
  }

  void send_rel_sender::stop() { join(); }

  void send_rel_sender::close()
  {
    stop();
    if (resend_start)
      end_resend(0);
    detach_ch();
    reader.close();
    attr = nullptr;
  }

  int32 send_rel_sender::attach_ch(tcp_buf_ch *p)
  {
    if (!p)
      return LBERR_ARGV_WRONG;
    if (!attr || !p->add_ref())
      return LBERR_OBJ_STATE_LIMIT;
    tcp_buf_ch *empty = nullptr;
    if (!atomic_cas_ptr(&pch, &empty, p))
    {
      p->sub_ref();
      return LBERR_OBJ_HAVE_EXIST;
    }
    trigger();
    return 0;
  }

  void send_rel_sender::detach_ch()
  {
    tcp_buf_ch *old = atomic_exchange_ptr(&pch, static_cast<tcp_buf_ch *>(nullptr));
    if (old)
      old->sub_ref();
  }

  void send_rel_sender::end_resend(int32 error)
  {
    const int64 first_unsent = resend_start;
    resend_start = 0;
    read_fail_count = 0;
    reader.close();
    pwriter->re_cmt();
    if (error && first_unsent)
      op->on_resend_failed(first_unsent, error);
  }

  bool send_rel_sender::deal_resend(tcp_buf_ch &ch)
  {
    // attr->seqno 为下一个发送序号，初始化时设置从1开始
    const int64 last = atomic_load64(&attr->seqno);
    if (resend_start >= last)
    {
      end_resend(0);
      return true;
    }

    int64 first = pwriter->get_stop_seqno();
    if ((first > 0 && resend_start < first) ||
        (!first && resend_start <= wal->max_write_seqno()))
    {
      const int32 bytes = wal->read_data(reader, resend_start, max_msglen);

      if (bytes > 0)
      {
        read_fail_count = 0;
        const int32 sent = ch.send_msg(reader.buf, bytes);
        if (sent == 0)
          return false;
        if (sent != bytes)
        {
          end_resend(LBERR_CH_LINK_BROKEN);
          return true;
        }
        if (reader.read_max_seqno + 1 == last)
        {
          end_resend(0);
          return true;
        }
        else
          resend_start = reader.read_max_seqno + 1;
      }
      else if (bytes < 0)
      {
        if (++read_fail_count >= 3)
        {
          end_resend(bytes);
          return true;
        }
        return false;
      }

      int64 tcmtno = pwriter->get_cmt_seqno();
      if (bytes == 0)
      {
        // 不在文件，不在队列中
        if (resend_start < tcmtno)
        {
          end_resend(LBERR_NOT_SUPPORT);
          return true;
        }
      }
      if (resend_start >= tcmtno)
      {
        pwriter->stop_cmt();
      }
      return false;
    }

    if (!first)
    {
      pwriter->stop_cmt();
      return false;
    }

    // 冻结期间队列地址稳定。但不可长期占据事件处理，处理一定数量，给其他不可靠消息机会发送。
    // 可靠队列在重传期间不发送，仅一次编号一个。
    int32 times = rel_once_num * 2;
    int64 pos = rel_que->get_read_pos();
    while (times > 0)
    {
      char *data = nullptr;
      const int64 rd = rel_que->read_get(data, pos);
      if (rd <= 0)
      {
        end_resend(LBERR_OBJ_READ_PART);
        return true;
      }
      send_rel_qhead *head = reinterpret_cast<send_rel_qhead *>(data);
      const int64 seq = atomic_load64(&head->seqno);
      if (seq <= 0 || seq > resend_start)
      {
        end_resend(LBERR_OBJ_READ_PART);
        return true;
      }
      pos = rel_que->next_pos(rd);
      if (seq < resend_start)
        continue;
      const int32 sent = ch.send_msg(reinterpret_cast<char *>(head + 1), head->len);
      if (sent == 0)
        return false;
      if (sent != head->len)
      {
        end_resend(LBERR_CH_LINK_BROKEN);
        return true;
      }
      if (seq + 1 == last)
      {
        end_resend(0);
        return true;
      }
      ++resend_start;
      times--;
    }
    return false;
  }

  bool send_rel_sender::need_work()
  {
    return unrel_que->get_used() > 0 || atomic_load64(&attr->sender_pos) < rel_que->get_write_pos();
  }

  void send_rel_sender::do_work()
  {
    // ---- 不可靠队列：尽力消息/重传事件/关闭事件 ----
    tcp_buf_ch *tch = atomic_load_ptr<tcp_buf_ch>(&pch);
    int64 pos = 0;
    int32 i = 0;

    for (; i < unrel_once_num; ++i)
    {
      char *pd = NULL;
      pos = unrel_que->read_get(pd);
      if (unlikely(pos <= 0))
        break;
      send_unrel_qhead *uh = (send_unrel_qhead *)pd;
      if (likely(0 == uh->type))
      {
        // 尽力消息：未上线（无通道或单次发送不足全长）即丢，F_E 记账
        char *msg = pd + sizeof(send_unrel_qhead);
        int32 mlen = uh->len;
        int32 terr = LBERR_CH_LINK_BROKEN;
        if (likely(NULL != tch))
        {
          terr = tch->send_msg(msg, mlen);
          if (terr == mlen)
          {
            terr = 0;
          }
          else if (terr == 0)
          {
            terr = LBERR_OBJ_IS_FULL;
          }
        }
        if (unlikely(terr < 0))
          op->on_msg_failed(msg, mlen, terr);
      }
      else if (1 == uh->type)
      {
        int64 tno;
        memcpy(&tno, pd + sizeof(send_unrel_qhead), sizeof(tno));
        unrel_que->read_cmt(uh->len + sizeof(send_unrel_qhead));
        tch = atomic_load_ptr<tcp_buf_ch>(&pch);
        if (unlikely(NULL == tch))
          continue;
        if (tno > 0)
        {
          if (resend_start)
          {
            if (tno < resend_start)
            {
              resend_start = tno;
              read_fail_count = 0;
            }
            continue; // 已有一个续传事件在队列中。
          }
          resend_start = tno;
          read_fail_count = 0;
        }
        else if (!resend_start)
          continue; // 上一次重传已结束。

        if (!deal_resend(*tch))
        {
          int32 tc = post_event(1, 0); // 续传按当前进度，不重新指定起点。
          if (tc < 0)
          {
            end_resend(tc);
          }
        }
        continue;
      }
      else if (2 == uh->type)
      {
        // 关闭事件：流终结，弃未发完前缀（防泄入下一连接流）
        if (resend_start > 0)
        {
          end_resend(LBERR_CH_LINK_BROKEN);
        }
        detach_ch();
        tch = nullptr;
      }
      unrel_que->read_cmt(uh->len + sizeof(send_unrel_qhead));
    }

    tch = atomic_load_ptr<tcp_buf_ch>(&pch);
    int32 tonce_num = rel_once_num;
    if (unlikely(resend_start > 0 || nullptr == tch))
    {
      // 重传减少发送推进
      tonce_num = unrel_once_num / 2;
    }
    i = 0;

    // ---- 可靠队列：盖章（重传期照常盖章不直发，由重放流兜底） ----
    pos = atomic_load64(&attr->sender_pos);
    for (; i < tonce_num; i++)
    {
      char *pd = NULL;
      int64 rd = rel_que->read_get(pd, pos);
      if (unlikely(rd <= 0))
        break;

      send_rel_qhead *qh = (send_rel_qhead *)pd;
      int64 tno = atomic_load64(&attr->seqno);
      op->set_seqno((char *)(qh + 1), qh->len, tno);

      if (likely(NULL != tch && resend_start == 0))
      {
        int32 rc = tch->send_msg((char *)(qh + 1), qh->len);
        if (rc <= 0)
        {
          if (rc < 0)
            tch->close_ch();
          break;
        }
      }
      atomic_store64(&(qh->seqno), tno);
      atomic_store64(&(attr->seqno), tno + 1);
      pos = rel_que->next_pos(rd);
      atomic_store64(&attr->sender_pos, pos);
    }
    if (i > 0)
    {
      pwriter->wake_writer();
    }
  }

  int32 send_rel_sender::post_event(int32 type, int64 seqno)
  {
    if (unlikely(!unrel_que || !unrel_que->is_inited()))
      return LBERR_OBJ_STATE_LIMIT;
    int32 bytes = sizeof(send_unrel_qhead);
    int32 evlen = 0;
    if (type == 1)
    {
      bytes += sizeof(seqno);
      evlen = sizeof(seqno);
    }

    char *data = NULL;
    const int64 pos = unrel_que->write_get_mth(data, bytes);
    if (unlikely(pos <= 0))
      return pos == 0 ? LBERR_OBJ_IS_FULL : (int32)pos;
    send_unrel_qhead *head = reinterpret_cast<send_unrel_qhead *>(data);
    head->len = evlen;
    head->type = type;
    if (type == 1)
    {
      memcpy(head + 1, &seqno, sizeof(seqno));
    }
    unrel_que->write_cmt_mth(pos, bytes);
    trigger();
    return 0;
  }

  int32 send_rel::enqueue_rel(const char *pmsg, int32 len)
  {
    if (unlikely(!rel_que.is_inited()))
      return LBERR_OBJ_STATE_LIMIT;
    if (unlikely(!pmsg || len <= 0))
      return LBERR_ARGV_WRONG;
    if (unlikely(len > sender.get_max_msglen()))
      return LBERR_OBJ_NUM_LIMIT;
    const int32 bytes = sizeof(send_rel_qhead) + len;
    char *data = NULL;
    const int64 pos = rel_que.write_get(data, bytes);
    if (unlikely(pos <= 0))
      return pos == 0 ? LBERR_OBJ_IS_FULL : (int32)pos;
    send_rel_qhead *head = reinterpret_cast<send_rel_qhead *>(data);
    atomic_store64(&head->seqno, 0);
    head->len = len;
    head->type = 0;
    std::memcpy(head + 1, pmsg, len);
    rel_que.write_cmt(pos, bytes);
    sender.trigger();
    return 0;
  }

  int32 send_rel::enqueue_rel_mth(const char *pmsg, int32 len)
  {
    if (unlikely(!rel_que.is_inited()))
      return LBERR_OBJ_STATE_LIMIT;
    if (unlikely(!pmsg || len <= 0))
      return LBERR_ARGV_WRONG;
    if (unlikely(len > sender.get_max_msglen()))
      return LBERR_OBJ_NUM_LIMIT;
    const int32 bytes = sizeof(send_rel_qhead) + len;
    char *data = NULL;
    const int64 pos = rel_que.write_get_mth(data, bytes);
    if (unlikely(pos <= 0))
      return pos == 0 ? LBERR_OBJ_IS_FULL : (int32)pos;
    send_rel_qhead *head = reinterpret_cast<send_rel_qhead *>(data);
    atomic_store64(&head->seqno, 0);
    head->len = len;
    head->type = 0;
    std::memcpy(head + 1, pmsg, len);
    rel_que.write_cmt_mth(pos, bytes);
    sender.trigger();
    return 0;
  }

  int32 send_rel::enqueue_unrel_mth(const char *pmsg, int32 len)
  {
    if (unlikely(!unrel_que.is_inited()))
      return LBERR_OBJ_STATE_LIMIT;
    if (unlikely(!pmsg || len <= 0))
      return LBERR_ARGV_WRONG;
    if (unlikely(len > sender.get_max_msglen()))
      return LBERR_OBJ_NUM_LIMIT;
    const int32 bytes = sizeof(send_unrel_qhead) + len;
    char *data = NULL;
    const int64 pos = unrel_que.write_get_mth(data, bytes);
    if (unlikely(pos <= 0))
      return pos == 0 ? LBERR_OBJ_IS_FULL : (int32)pos;
    send_unrel_qhead *head = reinterpret_cast<send_unrel_qhead *>(data);
    head->len = len;
    head->type = 0;
    std::memcpy(head + 1, pmsg, len);
    unrel_que.write_cmt_mth(pos, bytes);
    sender.trigger();
    return 0;
  }

  int32 send_rel::detach_ch() { return sender.post_event(2, 0); }

  int32 send_rel::req_resend(int64 start_seqno)
  {
    if (start_seqno < 0)
      return LBERR_ARGV_WRONG;
    if (start_seqno == 0)
      start_seqno = 1;
    return sender.post_event(1, start_seqno);
  }

  int32 send_rel::init(const char *file_path, const char *file_prename,
                       que_comm_head *rel_qhead, char *rel_qdata,
                       int64 rel_mem_size, int64 rel_design_size,
                       send_rel_op &callbacks, int64 unrel_que_size,
                       int32 sender_cpuid, int32 writer_cpuid,
                       int32 pollms, int32 max_msglen,
                       int32 is_continue)
  {
    if (unlikely(NULL == file_path || NULL == file_prename || NULL == rel_qhead || NULL == rel_qdata))
      return LBERR_ARGV_WRONG;
    if (unlikely(rel_mem_size <= 0 || rel_design_size <= 0 ||
                 unrel_que_size <= 0 || pollms < 0 ||
                 max_msglen <= 0 || max_msglen > SEND_REL_MAX_MSG_LEN))
      return LBERR_ARGV_WRONG;

    // 1) 可靠队列：共享内存挂接（恢复模式——保已提交内容，收拾死占位）
    int32 ret = rel_que.init(rel_qhead, rel_qdata, rel_mem_size,
                             rel_design_size, is_continue, 8, 0);
    if (unlikely(ret < 0))
      return ret;

    send_rel_attr *tpattr = (send_rel_attr *)(rel_que.get_user_data());
    if (tpattr->seqno <= 1 || is_continue == 0)
    {
      tpattr->seqno = 1;
      tpattr->sender_pos = rel_que.get_read_pos();
      tpattr->writer_pos = rel_que.get_read_pos();
      is_continue = 0;
    }

    // 2) WAL 文件恢复（锚链互核+撕裂截尾+游标复原）
    ret = rel_file.init_file(file_path, file_prename, is_continue);
    if (unlikely(ret < 0))
    {
      rel_que.close();
      return ret;
    }

    // 3) 账本+队列重推导（writer::init 内完成：seqno/sender_pos/cmt_seqno）
    ret = writer.init(&rel_que, tpattr, &rel_file, writer_cpuid, pollms);
    if (unlikely(ret < 0))
    {
      rel_file.close();
      rel_que.close();
      return ret;
    }

    // 4) 不可靠队列（进程内易失）
    ret = unrel_que.init(unrel_que_size, 8);
    if (unlikely(ret < 0))
    {
      rel_file.close();
      rel_que.close();
      return ret;
    }

    // 5) 发送引擎
    ret = sender.init(&unrel_que, &rel_que, tpattr, &rel_file,
                      &writer, callbacks, sender_cpuid,
                      pollms, max_msglen);
    if (unlikely(ret < 0))
    {
      unrel_que.close();
      rel_file.close();
      rel_que.close();
      return ret;
    }
    return 0;
  }

  int32 send_rel::start()
  {
    int32 ret = writer.start();
    if (unlikely(ret < 0))
      return ret;
    ret = sender.start();
    if (unlikely(ret < 0))
    {
      writer.stop();
      return ret;
    }
    return 0;
  }

  void send_rel::stop()
  {
    sender.stop();
    writer.stop();
  }

  void send_rel::close()
  {
    sender.close();
    writer.stop();
    unrel_que.close();
    rel_que.close(); // 只解挂不删 shm（重启续用）
    rel_file.close();
  }

} // namespace lb_common
