/* The library that dl.c opens: thread-local storage of a library loaded later goes through __tls_get_addr(). */
__thread long plugin_value = 40;

long plugin_add(long n)
{
    plugin_value += n;
    return plugin_value;
}
