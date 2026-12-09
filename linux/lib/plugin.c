/* Loaded with dlopen by dyntest: symbols, data and dynamic TLS. */
__thread int plugin_tls = 11;
int plugin_value = 42;

int plugin_add(int a, int b)
{
    return a + b;
}

int *plugin_tls_addr(void)
{
    return &plugin_tls;
}
