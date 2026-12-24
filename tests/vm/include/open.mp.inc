// The few natives jit_all.pwn uses. The test VM implements them, see vm.cpp.

#pragma rational Float

native printf(const format[], {Float, _}:...);
native format(output[], len = sizeof (output), const format[], {Float, _}:...);
native GetTickCount();
native GetMaxPlayers();
native SetTimer(const name[], interval, bool:repeat);
native CallLocalFunction(const name[], const specifiers[], {Float, _}:...);
native strlen(const string[]);
native strcmp(const string1[], const string2[], bool:ignorecase = false, length = cellmax);
native strcat(dest[], const source[], maxlength = sizeof (dest));
native heapspace();
native numargs();

native Float:float(value);
native Float:floatadd(Float:a, Float:b);
native Float:floatsub(Float:a, Float:b);
native Float:floatmul(Float:a, Float:b);
native Float:floatdiv(Float:a, Float:b);
native Float:floatabs(Float:value);
native floatcmp(Float:a, Float:b);

native Float:operator*(Float:a, Float:b) = floatmul;
native Float:operator/(Float:a, Float:b) = floatdiv;
native Float:operator+(Float:a, Float:b) = floatadd;
native Float:operator-(Float:a, Float:b) = floatsub;

stock bool:operator<(Float:a, Float:b)
    return floatcmp(a, b) < 0;
stock bool:operator>(Float:a, Float:b)
    return floatcmp(a, b) > 0;
stock bool:operator==(Float:a, Float:b)
    return floatcmp(a, b) == 0;
