#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <ctype.h>
#include <sys/wait.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>


// 保存命令行解析后的信息，包括 参数数组、 输入输出重定向路径 和 追加模式标志
typedef struct {
    char **argv;                // 指向参数指针数组
    const char *input_path;     // 输入重定向文件路径，<
    const char *output_path;    // 输出重定向文件路径, >, >>
    int append;                 // 输出重定向是否为追加模式
} Command;


// 判断字符是否为重定向操作符 '<' 或 '>' 或 '|' 或 '&'
static int is_operator(char c) {
    return c == '<' || c == '>' || c == '|' || c == '&';
}


// 输入一个指向字符串的指针 cursor，读取一个单词到 buffer 中，并更新 cursor 的位置
static int read_word(const char **cursor, char **buffer) {
    const char *input = *cursor;    // 保存当前输入位置
    char *output = *buffer;         // 保存当前输出位置
    char quote = '\0';              // quote 用来记录当前是否在引号内

    // 参数拆分循环
    while (*input != '\0') {
        char current = *(input++);      // 读取一个字符

        // 如果当前不在引号内，并且当前字符是空白字符或重定向操作符，说明一个单词已经结束
        if (quote == '\0' && (isspace((unsigned char)current) || is_operator(current))) {
            --input;        // 回退一个字符，留给下一次解析
            break;
        }    
        // 关闭引号
        if (current == quote) {
            quote = '\0';
            continue;
        }
        // 打开引号
        if (quote == '\0' && (current == '\'' || current == '"')) {
            quote = current;
            continue;
        }
        // 当前字符为反斜杠'\\'，并且不再单引号'\''内，进入反斜杠'\'的转义
        if (current == '\\' && quote != '\'') {
            // 命令末尾有一个反斜杠 \，但后面没有字符可以转义，报错
            if (*input == '\0') {
                fputs("shell: trailing backslash\n", stderr);
                return -1;
            }    
            // 在引号外，或在双引号内下一个字符是双引号'"'、反斜杠'\'、反引号'`'或'$'
            if (quote == '\0' || strchr("\"\\$`", *input) != NULL) {
                current = *(input++);
            }
        }
        *(output++) = current;      // 把处理后的字符写入参数缓冲区
    }
    // 若解析完后仍在引号内，报错
    if (quote != '\0') {
        fputs("shell: unclosed quote\n", stderr);
        return -1;
    }
    *(output++) = '\0';         // 在每个 argv[] 末尾加上 '\0'
    *cursor = input;            // 更新输入位置
    *buffer = output;           // 更新输出位置
    return 0;
}


// 跳过输入字符串开头的空白字符
static void skip_spaces(const char **input) {
    while (isspace((unsigned char)**input)) {
        ++*input;
    }
}


// 解析输入行，把命令拆分成参数数组和重定向路径，并返回命令数量
static int parse_line(const char *input, char *words, char **argv, Command *commands, size_t *count, int *background) {

    size_t argc = 0;                // 已存入 argv 的条目数，也是下一个空位的下标
    Command *command = commands;    // 当前正在解析的命令
    command->argv = argv;           // 初始化当前命令的参数数组
    skip_spaces(&input);            // 将 input 移到第一个非空白字符或 '\0' 处

    while (*input != '\0') {
        char operator = *input;     // 保存当前字符，判断是否为重定向操作符

        // 如果当前字符是 '&', 把整条命令标记为后台执行
        if (operator == '&') {
            ++input;                            // 跳过 '&'
            skip_spaces(&input);                // 跳过 '&' 后的空白字符
            if (*input != '\0' || argc == 0) {
                fputs("shell: & must follow a complete command at the end of the line\n", stderr);
                return -1;
            }
            *background = 1;                    // 标记为后台执行
            break;
        }

        // 如果当前字符是管道符 '|', 就结束当前命令的参数数组，并初始化下一个命令的参数数组
        if (operator == '|') {
            if (argc == 0 || command->output_path != NULL) {
                fputs("shell: pipe needs a command on the left without output redirection\n", stderr);
                return -1;
            }
            command->argv[argc] = NULL;        // 结束当前命令的参数数组
            argv = command->argv + argc + 1;    // 更新 argv 指针，指向下一个命令的参数数组
            ++command;                          // 移动到下一个命令
            command->argv = argv;               // 初始化下一个命令的参数数组
            argc = 0;                           // 重置参数计数器
            ++input;                            // 跳过管道符 '|'
            skip_spaces(&input);                // 跳过管道符后的空白字符
            continue;
        }

        // 如果当前字符是重定向操作符 '<' 或 '>'，就解析重定向文件路径
        if (is_operator(operator)) {
            // 如果当前命令不是第一个命令，并且是输入重定向 '<'，报错
            if (operator == '<' && command != commands) {
                fputs("shell: input redirection belongs on the first command\n", stderr);
                return -1;
            }
            ++input;        // 跳过重定向操作符
            int append = operator == '>' && *input == '>';    // 判断是否为追加模式
            input += append;        // 如果是追加模式，跳过第二个 '>'
            skip_spaces(&input);    // 跳过重定向操作符后的空白字符
            // 如果重定向操作符后没有文件路径，报错
            if (*input == '\0' || is_operator(*input)) {
                fputs("shell: expected a redirection filename\n", stderr);
                return -1;
            }
            // 根据操作符选择输入或输出路径
            const char **path = ((operator == '<') ? (&command->input_path) : (&command->output_path));
            // 如果已经有了重定向文件路径，报错
            if (*path != NULL) {
                fputs("shell: repeated redirection\n", stderr);
                return -1;
            }
            *path = words;        // 保存重定向文件路径
            // 判断是否为追加模式，如果是，就设置 command->append 为 1，否则为 0
            if (operator == '>') {
                command->append = append;       // 保存是否为追加模式
            }
        } else {
            command->argv[argc++] = words;      // 保存参数到 argv 中
        }

        // 读取下一个词
        if (read_word(&input, &words) < 0) {
            return -1;
        }
        skip_spaces(&input);
    }
    // 如果解析完后，当前命令没有参数，并且不是第一个命令，或者有输入输出重定向，报错
    if (argc == 0 && (command != commands || command->input_path != NULL || command->output_path != NULL)) {
        fputs("shell: expected a command\n", stderr);
        return -1;
    }
    command->argv[argc] = NULL;
    *count = (argc == 0) ? 0 : (size_t)(command - commands) + 1;    // 保存命令数量
    return 0;
}


// 把标准输入或标准输出接到指定文件
static int redirect_file(const char *path, int flags, int destination) {
    if (path == NULL) {
        return 0;
    }
    int fd = open(path, flags, 0666);   // 用 open() 打开重定向的目标文件，并把返回的文件描述符存进 fd
    if (fd < 0) {
        perror(path);
        return -1;
    }
    // 判断 open() 返回的文件描述符是否已经是重定向的目标编号
    if (fd == destination) {
        return 0;
    }
    int result = dup2(fd, destination);     // 用 dup2() 让 destination 指向 fd 打开的文件，并把调用结果存入 result
    if (result < 0) {
        perror("dup2");
    }
    close(fd);
    return result < 0 ? -1 : 0;
}


// 设置命令的输入数处重定向
static int redirect_command(const Command *command) {
    int flags = O_WRONLY | O_CREAT | (command->append ? O_APPEND : O_TRUNC);    // 设置文件打开标志
                  /*    只写     */                     /*   >>   :    >  */
    if (redirect_file(command->input_path, O_RDONLY, STDIN_FILENO) < 0) {
        return -1;
    }
    return redirect_file(command->output_path, flags, STDOUT_FILENO);
}


// 切换工作目录
static void change_directory(char *const argv[], char **previous) {
    const char *target = argv[1];           // 目标目录
    // cd 最多接受一个路径参数，否则报错
    if (target != NULL && argv[2] != NULL) {        
        fputs("cd: too many arguments\n", stderr);
        return;
    }

    // 如果 target 为 "-"，就切换到上一个工作目录
    int print_path = ((target != NULL) && (strcmp(target, "-") == 0));
    if (print_path) {
        target = *previous;
    } else if (target == NULL) {
        target = getenv("HOME");
    }
    // 如果 target 为空，说明没有上一个目录，或者没有 HOME 环境变量，报错
    if (target == NULL) {
        fputs(print_path ? "cd: no previous directory\n" : "cd: HOME is unset\n", stderr);
        return;
    }

    // 获取当前工作目录
    char *old = getcwd(NULL, 0);                   
    // 如果获取失败，报错
    if (old == NULL) {
        perror("getcwd");
        return;
    }
    // 切换目录，如果切换目录失败，报错
    if (chdir(target) < 0) {
        perror("cd");
        free(old);
        return;
    }
    // 如果 target 为 "-"，就打印切换后的目录
    if (print_path) {
        puts(target);
        fflush(stdout);
    }
    // 释放旧记录，把切换前的目录保存为新的 previous
    free(*previous);
    *previous = old;
}


// 回收已经退出的子进程
static void reap_children(int signal_number) {
    
    (void)signal_number;            // 告诉编译器不用这个参数
    int saved_errno = errno;        // 保存信号处理前的 errno
    
    // WNOHANG: 当前没有可回收的子进程时立刻返回，避免在处理函数里等待
    while (waitpid(-1, NULL, WNOHANG) > 0) {
    } 
    errno = saved_errno;
}



static int install_handlers(void) {
    
    struct sigaction action = { 0 };        // 准备一份信号处理配置
    sigemptyset(&action.sa_mask);           // 设为空集合

    action.sa_handler = SIG_IGN;            // SIG_IGN 表示忽略信号
    // 配置到 SIGINT
    if (sigaction(SIGINT, &action, NULL) < 0) {
        return -1;
    }

    action.sa_handler = reap_children;              // 把函数地址交给系统，收到 SIGCHLD 时由系统调用它
    action.sa_flags = SA_RESTART | SA_NOCLDSTOP;
    return sigaction(SIGCHLD, &action, NULL);       // 把 action 中的处理函数、屏蔽集合和标志应用到 SIGCHLD
}


// 执行子进程
static void run_child(const Command *command, int input, const int next[2], char *previous, int background, const sigset_t *old_mask) {

    struct sigaction action = { 0 };        // 创建配置
    sigemptyset(&action.sa_mask);           // 不额外阻塞其他信号
    action.sa_handler = background ? SIG_IGN : SIG_DFL;     // 选择行为
    // 让前面的行为生效
    if (sigaction(SIGINT, &action, NULL) < 0) {
        perror("sigaction");
        _exit(1);
    }
    // 恢复 SIGCHLD 的默认行为
    action.sa_handler = SIG_DFL;
    if (sigaction(SIGCHLD, &action, NULL) < 0 || sigprocmask(SIG_SETMASK, old_mask, NULL) < 0) {
        perror("child signal setup");
        _exit(1);
    }
    // 给没有其他输入来源的后台命令，把标准输入接到 /dev/null。这样它读取标准输入时会立即遇到 EOF，避免和 shell 一起从终端读取用户输入
    if (background && input < 0 && command->input_path == NULL && redirect_file("/dev/null", O_RDONLY, STDIN_FILENO) < 0) {
        _exit(1);
    }

    // 如果 input >= 0，说明有输入重定向，把标准输入接到 input 上
    // 如果 next[1] >= 0，说明有输出重定向，把标准输出接到 next[1] 上
    if ((input >= 0 && dup2(input, STDIN_FILENO) < 0) || (next[1] >= 0 && dup2(next[1], STDOUT_FILENO) < 0)) {
        perror("dup2");
        _exit(1);
    }
    // 关闭不需要的文件描述符
    if (input >= 0) {
        close(input);
    }
    if (next[0] >= 0) {
        close(next[0]);
        close(next[1]);
    }
    // 执行重定向，如果失败，退出子进程
    if (redirect_command(command) < 0) {
        _exit(1);
    }

    char *const *argv = command->argv;      // 获取命令参数
    // 如果是 cd 命令，就在子进程中切换目录，并退出
    if (strcmp(argv[0], "cd") == 0) {
        change_directory(argv, &previous);
        fflush(stdout);
        _exit(0);
    }
    // 如果是 exit 命令，就退出子进程
    if (strcmp(argv[0], "exit") == 0) {
        _exit(0);
    }
    execvp(argv[0], argv);      // 执行命令
    int error = errno;          // 保存错误码
    fprintf(stderr, "shell: %s: %s\n", argv[0], strerror(error));       // 打印错误原因
    _exit(error == ENOENT ? 127 : 126);     // 结束子进程
}

// 执行管道命令
static void run_pipeline(const Command *commands, size_t count, char *previous, int background) {
    
    pid_t *children = calloc(count, sizeof(*children));      // 保存子进程的 PID
    if (children == NULL) {
        perror("calloc");
        return;
    }

    // 暂时阻塞 SIGCHLD 和 SIGINT，并保存原来的信号屏蔽设置，保护接下来创建、设置和等待子进程的过程
    sigset_t blocked;                   // 信号集合
    sigset_t old_mask;                  // 保存阻塞信号之前的屏蔽设置
    sigemptyset(&blocked);              // 清空 blocked
    sigaddset(&blocked, SIGCHLD);       // 阻塞 SIGCHLD ，避免两处代码争着回收子进程
    sigaddset(&blocked, SIGINT);        // 阻塞 SIGINT ，保护子进程设置阶段
    if (sigprocmask(SIG_BLOCK, &blocked, &old_mask) < 0) {
        perror("sigprocmask");
        free(children);
        return;
    }

    int input = -1;      // 保存上一个管道的读端文件描述符
    size_t started = 0;     // 已经启动的命令数量
    // 循环启动每个命令
    for (; started < count; started++) {
        int next[2] = { -1, -1 };       // 保存下一个命令的输入输出文件描述符
        // 如果不是最后一个命令，就创建管道
        if (started + 1 < count && pipe(next) < 0) {
            perror("pipe");
            break;
        }
        pid_t child = fork();       // 创建子进程
        // child < 0 创建失败;  child == 0 子进程； child > 0 父进程
        if (child == 0) {
            run_child(&commands[started], input, next, previous, background, &old_mask);      // 在子进程中执行命令
        }
        // 父进程关闭不需要的文件描述符
        if (input >= 0) {
            close(input);
        }
        // 如果不是最后一个命令，就关闭管道的写端
        if (next[1] >= 0) {
            close(next[1]);
        }
        input = next[0];            // 保存下一个命令的输入文件描述符

        // 如果创建子进程失败，就报错并退出循环
        if (child < 0) {
            perror("fork");
            break;
        }
        children[started] = child;      // 保存子进程的 PID
    }

    // 父进程等待所有子进程结束，如果等待被信号打断，就再等一次
    if (input >= 0) {
        close(input);
    }
    // 如果有子进程启动失败，就杀死已经启动的子进程
    if (started < count) {
        for (size_t i = 0; i < started; i++) {
            kill(children[i], SIGKILL);      // 如果有子进程启动失败，就杀死已经启动的子进程
        }
    }
    // 等待所有子进程结束
    for (size_t i = 0; (!background || started < count) && i < started; i++) {
        while(waitpid(children[i], NULL, 0) < 0) {
            if (errno != EINTR) {
                perror("waitpid");
                break;
            }
        }
    }

    // 解除临时阻塞
    if (sigprocmask(SIG_SETMASK, &old_mask, NULL) < 0) {
        perror("sigprocmask");
    }
    free(children);
    return;
}


// 根据命令类型，分发执行命令
static int dispatch(const Command *command, size_t count, char **previous, int background) {

    // 有多余的管道命令时，交给 run_pipeline() 执行
    if (count > 1 || background) {
        run_pipeline(command, count, *previous, background);
        return 0;
    }
    char *const *argv = command->argv;              // 获取命令参数
    int is_exit = strcmp(argv[0], "exit") == 0;     // 判断是否为 exit 命令
    // 如果不是 exit 或 cd 命令，就执行命令
    if (!is_exit && strcmp(argv[0], "cd") != 0) {
        run_pipeline(command, count, *previous, background);
        return 0;
    }

    // 如果是 exit 或 cd 命令，就在 Shell 进程中执行
    if (command->input_path != NULL) {
        int input = open(command->input_path, O_RDONLY);      // 打开输入重定向文件
        if (input < 0) {
            perror(command->input_path);
            return 0;
        }
        close(input);
    }

    int saved_output = -1;      // 保存标准输出的文件描述符
    // 如果有输出重定向，就先保存标准输出的文件描述符
    if (command->output_path != NULL) {
        fflush(stdout);      // 刷新标准输出缓冲区
        saved_output = dup(STDOUT_FILENO);      // 保存标准输出的文件描述
        if (saved_output < 0) {
            perror("dup");
            return 0;
        }

        int flags = O_WRONLY | O_CREAT | (command->append ? O_APPEND : O_TRUNC);      // 设置文件打开标志
        if (redirect_file(command->output_path, flags, STDOUT_FILENO) < 0) {
            close(saved_output);
            return 0;
        }
    }
    
    if (!is_exit) {
        change_directory(argv, previous);      // 切换工作目录
    }
    if (saved_output >= 0) {
        fflush(stdout);         // 刷新标准输出缓冲区
        // 恢复标准输出的文件描述符，如果恢复失败且不是被信号打断，就报错
        while (dup2(saved_output, STDOUT_FILENO) < 0) {
            if (errno != EINTR) {
                perror("dup2");
                break;
            }
        }
        close(saved_output);      // 关闭保存的标准输出文件描述符
    }
    return is_exit;      // 返回是否为 exit 命令
}


int main(void) {

    // 设置 shell 的信号处理规则
    if (install_handlers() < 0) {
        perror("sigaction");
        return EXIT_FAILURE;
    }

    char *line = NULL;                              // 记录输入的位置
    char *previous = NULL;                          // 记录上一个工作目录
    size_t capacity = 0;                            // 缓冲区大小
    int interactive = isatty(STDIN_FILENO);         // 判断是否显示提示符
    int result = EXIT_SUCCESS;                      // 保存 Shell 退出状态

    while (1) {
        // 如果是交互式模式，就显示提示符，并且在提示符中显示当前工作目录
        if (interactive) {
            char *directory = getcwd(NULL, 0);      // 获取当前工作目录
            printf("%s shell$ ", directory != NULL ? directory : "?");      // 显示提示符
            free(directory);                        // 释放 getcwd() 分配的内存
            fflush(stdout);
        }

        ssize_t length = getline(&line, &capacity, stdin);      // 读入的字节数
        // 返回 -1 时，区分'输入结束'和'读取出错'
        if (length < 0) {
            // feof 返回 0 ，读取出错
            if (!feof(stdin)) {
                perror("getline");
                result = EXIT_FAILURE;
            }
            break;
        }
        // 如果最后一个字符是换行符，就去掉它
        if (length > 0 && line[length - 1] == '\n') {
            line[length - 1] = '\0';
        }

        char **argv = calloc((ssize_t)length + 1, sizeof(*argv));   // 分配 length + 1 个指针位置
        char *words = malloc((ssize_t)length + 1);                  // 分配 length + 1 个字节，用来存拆出的字符串
        Command *commands = calloc((ssize_t)length / 2 + 1, sizeof(*commands));        // 分配 length / 2 + 1 个 Command 结构体
        if (argv == NULL || words == NULL || commands == NULL) {
            perror("allocation");
            free(argv);
            free(words);
            free(commands);
            result = EXIT_FAILURE;
            break;
        }
        
        size_t count = 0;           // 命令数量
        int should_exit = 0;        // 是否退出 Shell
        int background = 0;         // 后台进程
        // 解析输入行，如果解析成功且有命令，就分发执行
        if (parse_line(line, words, argv, commands, &count, &background) == 0 && count > 0) {
            should_exit = dispatch(commands, count, &previous, background);
        }
        free(words);        // 释放拆出的字符串
        free(argv);         // 释放参数数组
        free(commands);      // 释放 Command 结构体
        if (should_exit) {
            break;
        }
    }
    free(previous);
    free(line);
    return result;
}