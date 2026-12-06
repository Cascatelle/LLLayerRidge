float hbDepth(float z, float radius) {
    // Near = 1 for the virtual camera. Only the native depth consumers need this conversion.
    return min(0.99999994, radius/(radius-1.0)*(1.0-1.0/max(z,1.0)));
}
